#include "vsl/text/parser.hpp"
#include "fast_lexer.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace vsl::text {

namespace {

struct ParseError : std::runtime_error {
    std::string code;
    u32 line;
    u32 col;
    ParseError(std::string c, std::string msg, u32 l, u32 col_v)
        : std::runtime_error(std::move(msg)), code(std::move(c)), line(l), col(col_v) {}
};

bool is_tail_start(TokKind k) noexcept {
    switch (k) {
        case TokKind::Colon:
        case TokKind::Equals:
        case TokKind::LArrow:
        case TokKind::RArrow:
        case TokKind::BiArrow:
        case TokKind::FatArrow:
        case TokKind::LBrace:
        case TokKind::LBracket:
            return true;
        default:
            return false;
    }
}

bool is_stop(TokKind k) noexcept {
    switch (k) {
        case TokKind::Comma:
        case TokKind::Newline:
        case TokKind::RBrace:
        case TokKind::RBracket:
        case TokKind::RParen:
        case TokKind::Eof:
            return true;
        default:
            return false;
    }
}

class Parser {
public:
    Parser(detail::StreamLexer& lex, Model& model, Diags& diags)
        : lex_(lex), m_(model), diags_(diags) {}

    void parse_document() {
        if (lex_.source().size() > 4096) reserve_records();
        skip_seps();
        bool frames_allowed = true;
        while (!at(TokKind::Eof)) {
            if (cur().kind == TokKind::RBrace ||
                cur().kind == TokKind::RBracket ||
                cur().kind == TokKind::RParen) {
                const auto& t = cur();
                diags_.error("E0102", "unexpected `" + std::string(lex_.raw_text(t)) + "` at top level",
                             t.line, lex_.token_col(t));
                advance();
                skip_seps();
                continue;
            }
            const size_t before = lex_.consumed();
            try {
                if (at(TokKind::Bang)) {
                    parse_metadata_decl();
                    frames_allowed = false;
                } else {
                    const u32 eid = parse_entry(false, frames_allowed);
                    if (eid != kNullId) m_.root_entries.push_back(eid);
                    frames_allowed = eid == kNullId;
                }
            } catch (const ParseError& e) {
                diags_.error(e.code, e.what(), e.line, e.col);
                recover();
            }
            skip_seps();
            if (lex_.consumed() == before && !at(TokKind::Eof)) advance();
        }
        check_members(m_.root_entries);
    }

private:
    struct SpanMark {
        size_t consumed;
        u32 offset;
        u32 line;
    };

    struct ScratchGuard {
        std::vector<u32>& buf;
        size_t base;
        ~ScratchGuard() { buf.resize(base); }
    };

    void reserve_records() {
        const size_t est = std::min<size_t>(lex_.source().size() / 24, 4096);
        m_.entries.reserve(1 + est);
        m_.tails.reserve(1 + est * 2);
        m_.values.reserve(1 + est);
        m_.parts.reserve(1 + est * 2);
        m_.refs.reserve(1 + est * 2);
        m_.chld.reserve(est * 3);
        m_.spans.reserve(1 + est * 5);
    }

    const detail::FastToken& cur() { return lex_.cur(); }
    const detail::FastToken& peek(size_t k = 1) { return lex_.peek(k); }
    void advance() { lex_.advance(); }

    bool at(TokKind k) { return cur().kind == k; }

    bool match(TokKind k) {
        if (at(k)) {
            advance();
            return true;
        }
        return false;
    }

    ParseError make_error(std::string code, std::string msg, const detail::FastToken& t) const {
        return ParseError(std::move(code), std::move(msg), t.line, lex_.token_col(t));
    }

    void expect(TokKind k, const char* what) {
        const auto& t = cur();
        if (t.kind != k) {
            throw make_error("E0101", std::string("expected ") + what + ", found `" + std::string(lex_.raw_text(t)) + "`", t);
        }
        advance();
    }

    detail::FastToken expect_tok(TokKind k, const char* what) {
        const auto& t = cur();
        if (t.kind != k) {
            throw make_error("E0101", std::string("expected ") + what + ", found `" + std::string(lex_.raw_text(t)) + "`", t);
        }
        detail::FastToken copy = t;
        advance();
        return copy;
    }

    bool is_ref_start(const detail::FastToken& t) const noexcept {
        if (t.kind == TokKind::Ident) {
            const auto txt = lex_.raw_text(t);
            return txt != "nan" && txt != "inf";
        }
        switch (t.kind) {
            case TokKind::QIdent:
            case TokKind::Slash:
            case TokKind::Dot:
            case TokKind::DotDot:
            case TokKind::Hash:
                return true;
            default:
                return false;
        }
    }

    SpanMark mark() {
        const auto& t = cur();
        return {lex_.consumed(), t.offset, t.line};
    }

    u32 span_from(SpanMark begin) {
        if (begin.consumed >= lex_.consumed()) return kNullId;
        const u32 end_off = lex_.last_end();
        if (end_off < begin.offset) return kNullId;
        Span sp;
        sp.file = 0;
        sp.offset = begin.offset;
        sp.length = end_off - begin.offset;
        sp.line = begin.line;
        return m_.add_span(sp);
    }

    void skip_seps() {
        while (at(TokKind::Newline) || at(TokKind::Comma)) advance();
    }

    void recover() {
        while (true) {
            TokKind k = cur().kind;
            if (k == TokKind::Newline || k == TokKind::Comma ||
                k == TokKind::RBrace || k == TokKind::RBracket ||
                k == TokKind::RParen || k == TokKind::Eof) {
                if (k == TokKind::Newline || k == TokKind::Comma) advance();
                return;
            }
            advance();
        }
    }

    bool at_annotation() {
        return at(TokKind::Hash) && peek().kind == TokKind::LBracket;
    }

    void error_at_span(std::string code, std::string msg, u32 span) {
        const Span sp = m_.spans[span];
        diags_.error(std::move(code), std::move(msg), sp.line, detail::col_at(lex_.source(), sp.offset));
    }

    void check_members(std::span<const u32> ids) {
        std::optional<std::unordered_set<std::string>> paths;
        ++member_scope_;
        for (u32 id : ids) {
            const auto& entry = m_.entries[id];
            const auto& ref = m_.refs[entry.head];
            if (!entry.head || (ref.parts_cnt == 1 && m_.parts[m_.chld[ref.parts_off]].ordinal != kNoOrdinal)) {
                error_at_span("E0104", "root and object members require names; use a list for anonymous entries", entry.span);
                continue;
            }
            bool duplicate;
            if (ref.scope == RefScope::None && ref.parts_cnt == 1) {
                const auto& part = m_.parts[m_.chld[ref.parts_off]];
                const auto slot = static_cast<size_t>(part.name) * 2 + part.quoted;
                if (slot >= member_seen_.size()) member_seen_.resize(slot + 1);
                duplicate = member_seen_[slot] == member_scope_;
                member_seen_[slot] = member_scope_;
            } else {
                if (!paths) paths.emplace();
                duplicate = !paths->insert(m_.format_ref(entry.head)).second;
            }
            if (duplicate) {
                error_at_span("E0202", "duplicate member `" + m_.format_ref(entry.head) + "`", ref.span);
            }
        }
    }

    bool try_frame(std::vector<u32>& prefix) {
        if (!at(TokKind::Ident)) return false;
        const auto raw = lex_.raw_text(cur());
        if (raw != "package" && raw != "using") return false;
        const auto saved = lex_.save();
        const size_t saved_diags = diags_.items.size();
        try {
            const bool is_pkg = (raw == "package");
            const std::string word(raw);
            advance();
            u32 rid = parse_ref();
            if (!at(TokKind::Newline) && !at(TokKind::Eof) && !at_annotation()) {
                lex_.restore(saved);
                diags_.items.resize(saved_diags);
                return false;
            }
            const auto& path = m_.refs[rid];
            if (path.scope != RefScope::Abs) {
                diags_.error("E0205", "`" + word + "` path must be absolute", cur().line, lex_.token_col(cur()));
            }
            for (u32 i = 0; i < path.parts_cnt; ++i) {
                if (m_.parts[m_.chld[path.parts_off + i]].ordinal != kNoOrdinal) {
                    error_at_span("E0205", "package paths may not contain list indices", path.span);
                    break;
                }
            }
            if (at_annotation()) {
                try {
                    parse_trailing_ref_decorators(prefix);
                } catch (const ParseError& err) {
                    diags_.error(err.code, err.what(), err.line, err.col);
                    while (!at(TokKind::Newline) && !at(TokKind::Eof)) advance();
                }
            }
            auto [moff, mcnt] = m_.push_chld(prefix);
            if (is_pkg) {
                if (m_.package_ref != kNullId) {
                    diags_.error("E0202", "duplicate `package`", cur().line, lex_.token_col(cur()));
                }
                m_.package_ref = rid;
                m_.package_mounts_off = moff;
                m_.package_mounts_cnt = mcnt;
            } else {
                m_.usings.push_back(UsingRec{rid, moff, mcnt});
            }
            match(TokKind::Newline);
            return true;
        } catch (const ParseError&) {
            lex_.restore(saved);
            diags_.items.resize(saved_diags);
            return false;
        }
    }

    u32 parse_metadata_name(bool declaration) {
        const auto begin = mark();
        if (at(TokKind::Int)) {
            const auto txt = lex_.raw_text(cur());
            if (txt.find_first_not_of("0123456789") != std::string_view::npos ||
                (txt.size() > 1 && txt[0] == '0'))
                throw make_error("E0132", "expected a nonnegative decimal metadata ID", cur());
            if (peek().offset == cur().offset + cur().length && is_ref_start(peek()))
                throw make_error("E0132", "expected a separator after numeric metadata ID", peek());
            PartRec part;
            part.name = m_.intern_string(txt);
            advance();
            RefRec ref;
            ref.parts_off = static_cast<u32>(m_.chld.size());
            m_.chld.push_back(m_.add_part(part));
            ref.parts_cnt = 1;
            ref.span = span_from(begin);
            return m_.add_ref(ref);
        }
        if (!at(TokKind::Ident) && !at(TokKind::QIdent) && (declaration || !at(TokKind::Slash)))
            throw make_error("E0132", "expected a metadata name or numeric ID", cur());
        const u32 begin_line = cur().line;
        const u32 begin_col = lex_.token_col(cur());
        const u32 id = parse_ref();
        const auto& ref = m_.refs[id];
        if (ref.scope != RefScope::Abs && ref.parts_cnt != 1)
            throw ParseError("E0132", "metadata names are local; use an absolute path for external references", begin_line, begin_col);
        for (u32 i = 0; i < ref.parts_cnt; ++i) {
            if (m_.parts[m_.chld[ref.parts_off + i]].ordinal != kNoOrdinal)
                throw ParseError("E0132", "metadata names cannot carry ordinals", begin_line, begin_col);
        }
        return id;
    }

    void parse_metadata_decl() {
        const auto begin = mark();
        expect(TokKind::Bang, "`!`");
        EntryRec decl;
        decl.head = parse_metadata_name(true);
        expect(TokKind::Equals, "`=`");
        std::vector<u32> items;
        parse_mount_list(items);
        end_entry();
        const auto [off, cnt] = m_.push_chld(items);
        decl.mounts_off = off;
        decl.mounts_cnt = cnt;
        decl.span = span_from(begin);
        m_.metadata_decls.push_back(m_.add_entry(decl));
    }

    u32 parse_mount_item(SpanMark span_begin) {
        DepthGuard dg(*this);
        MountRec mr;
        if (match(TokKind::Bang)) {
            mr.is_ref = true;
            mr.path = parse_metadata_name(false);
            if (at(TokKind::LBrace) || at(TokKind::LBracket) || at(TokKind::LParen) || at(TokKind::Equals))
                throw make_error("E0131", "metadata references cannot carry a payload", cur());
            mr.span = span_from(span_begin);
            return m_.add_mount(mr);
        }
        if (at_annotation()) throw make_error("E0130", "nested annotations are not allowed", cur());
        if (is_ref_start(cur())) mr.path = parse_ref();
        else if (!at(TokKind::LBrace)) throw make_error("E0132", "expected a metadata item", cur());
        if (at(TokKind::Equals)) throw make_error("E0132", "use `Tag(value)` or `Tag{...}` for metadata", cur());
        if (at(TokKind::LBrace)) {
            mr.payload_kind = MountPayloadKind::Container;
            mr.payload = parse_container(ContainerKind::Brace, ContainerRole::Bag, true);
        } else if (at(TokKind::LBracket)) {
            mr.payload_kind = MountPayloadKind::Container;
            mr.payload = parse_container(ContainerKind::Bracket, ContainerRole::List, true);
        } else if (match(TokKind::LParen)) {
            MetaDepthGuard meta(*this, true);
            if (!at(TokKind::RParen)) {
                mr.payload_kind = MountPayloadKind::Value;
                mr.payload = parse_value();
            }
            expect(TokKind::RParen, "`)`");
        }
        mr.span = span_from(span_begin);
        return m_.add_mount(mr);
    }

    void parse_mount_list(std::vector<u32>& out) {
        expect(TokKind::LBracket, "`[`");
        while (match(TokKind::Newline)) {}
        if (at(TokKind::RBracket)) throw make_error("E0132", "metadata list cannot be empty", cur());
        do {
            out.push_back(parse_mount_item(mark()));
            if (at(TokKind::RBracket)) break;
            if (!match(TokKind::Comma) && !at(TokKind::Newline))
                throw make_error("E0132", "expected `,`, newline or `]` after metadata item", cur());
            while (match(TokKind::Newline)) {}
        } while (!at(TokKind::RBracket));
        advance();
    }

    std::vector<u32> parse_prefix_decorators() {
        std::vector<u32> out;
        while (at_annotation()) {
            if (in_meta_depth_ > 0) throw make_error("E0130", "nested annotations are not allowed", cur());
            if (cur().offset + cur().length != peek().offset)
                throw make_error("E0132", "expected `#[` with no intervening space", cur());
            advance();
            parse_mount_list(out);
            bool saw_comma = false;
            while (at(TokKind::Newline) || at(TokKind::Comma)) {
                if (at(TokKind::Comma)) saw_comma = true;
                advance();
            }
            if (saw_comma && !at_annotation()) {
                diags_.error("E0136", "trailing comma after decorator before host", cur().line, lex_.token_col(cur()));
                break;
            }
        }
        return out;
    }

    void parse_trailing_ref_decorators(std::vector<u32>& out) {
        while (at_annotation()) {
            if (in_meta_depth_ > 0) throw make_error("E0130", "nested annotations are not allowed", cur());
            if (cur().offset + cur().length != peek().offset)
                throw make_error("E0132", "expected `#[` with no intervening space", cur());
            const detail::FastToken start = cur();
            advance();
            const size_t before = out.size();
            parse_mount_list(out);
            for (size_t i = before; i < out.size(); ++i) {
                if (!m_.mounts[out[i]].is_ref) {
                    throw make_error("E0135", "trailing metadata must contain only `!ref` references", start);
                }
            }
        }
    }

    u32 parse_entry(bool value_context, bool allow_frame = false) {
        DepthGuard dg(*this);
        const auto span_begin = mark();
        std::vector<u32> prefix;
        if (at_annotation()) {
            prefix = parse_prefix_decorators();
            if (at(TokKind::RBrace) || at(TokKind::RBracket) ||
                at(TokKind::RParen) || at(TokKind::Eof)) {
                diags_.error("E0133", "decorator has no host Entry", cur().line, lex_.token_col(cur()));
                u32 eid = m_.reserve_entry();
                auto [moff, mcnt] = m_.push_chld(prefix);
                m_.entries[eid].mounts_off = moff;
                m_.entries[eid].mounts_cnt = mcnt;
                m_.entries[eid].span = span_from(span_begin);
                return eid;
            }
        }

        if (allow_frame && try_frame(prefix)) return kNullId;
        if (!value_context && at(TokKind::At)) {
            throw make_error("E0132", "`@` is only valid as a value-position data reference; use `#[...]` for metadata", cur());
        }
        u32 eid = m_.reserve_entry();
        u32 head = kNullId;
        std::vector<u32> typeargs;
        u32 params = kNullId;

        if (is_ref_start(cur())) {
            head = parse_ref();
            if (at(TokKind::LAngle)) {
                typeargs = parse_type_args();
            }
        }
        if (at(TokKind::LParen)) {
            if (head == kNullId) {
                diags_.error("E0121", "a parameter group needs a head", cur().line, lex_.token_col(cur()));
            }
            params = parse_container(ContainerKind::Paren, ContainerRole::Params, false);
        }
        if (head == kNullId && (at(TokKind::Colon) || at(TokKind::Equals) || at(TokKind::FatArrow))) {
            diags_.error("E0120", "a headless entry cannot have `:` / `=` / `=>`", cur().line, lex_.token_col(cur()));
        }

        u32 tail = parse_tail(head != kNullId);
        const auto& mounts = prefix;

        if (head == kNullId && params == kNullId && tail == kNullId && mounts.empty()) {
            throw make_error("E0102", "expected an entry", cur());
        }

        if (value_context && head != kNullId && tail == kNullId && params == kNullId && typeargs.empty()) {
            if (!mounts.empty()) {
                diags_.error("E0133", "a bare reference value cannot carry decorators", cur().line, lex_.token_col(cur()));
            }
            ValueRec vr;
            vr.kind = ValueKind::Ref;
            vr.payload = head;
            u32 vid = m_.add_value(vr);
            TailRec tr;
            tr.kind = TailKind::Bare;
            tr.a = vid;
            tail = m_.add_tail(tr);
            head = kNullId;
        }

        if (!value_context && at_annotation()) {
            parse_trailing_ref_decorators(prefix);
        }

        if (!mounts.empty() && head == kNullId && params == kNullId && tail != kNullId) {
            const auto& tr = m_.tails[tail];
            if (tr.kind == TailKind::Bare && tr.a != kNullId) {
                ValueKind vk = m_.values[tr.a].kind;
                if (vk == ValueKind::Int || vk == ValueKind::Float || vk == ValueKind::String ||
                    vk == ValueKind::NaN || vk == ValueKind::Inf || vk == ValueKind::NegInf) {
                    diags_.error("E0133", "a pure scalar value cannot carry decorators", cur().line, lex_.token_col(cur()));
                }
            }
        }

        if (head != kNullId && tail == kNullId && !at_annotation() &&
            (at(TokKind::Int) || at(TokKind::Float) || at(TokKind::String) || is_ref_start(cur()))) {
            diags_.error("E0122", "a head cannot be followed by a bare value", cur().line, lex_.token_col(cur()));
            (void)parse_value();
        }

        end_entry();
        auto [toff, tcnt] = typeargs.empty() ? std::pair<u32, u32>{0u, 0u} : m_.push_chld(typeargs);
        auto [moff, mcnt] = mounts.empty() ? std::pair<u32, u32>{0u, 0u} : m_.push_chld(mounts);
        auto& er = m_.entries[eid];
        er.head = head;
        er.typeargs_off = toff;
        er.typeargs_cnt = tcnt;
        er.params = params;
        er.tail = tail;
        er.mounts_off = moff;
        er.mounts_cnt = mcnt;
        er.span = span_from(span_begin);
        return eid;
    }

    void end_entry() {
        if (is_stop(cur().kind)) return;
        if (at_annotation()) throw make_error("E0135", "metadata must precede its host", cur());
        if (is_tail_start(cur().kind)) {
            throw make_error("E0110", "an entry has one tail; a second connective is not allowed", cur());
        }
        throw make_error("E0102", "unexpected token `" + std::string(lex_.raw_text(cur())) + "` after entry", cur());
    }

    u32 parse_tail(bool has_head) {
        const auto begin = mark();
        const size_t first = m_.tails.size();
        u32 id = parse_tail_impl(has_head);
        u32 sp = span_from(begin);
        for (size_t i = first; i < m_.tails.size(); ++i) {
            if (m_.tails[i].span == 0) m_.tails[i].span = sp;
        }
        return id;
    }

    u32 parse_tail_impl(bool has_head) {
        if (match(TokKind::Colon)) {
            u32 typ = parse_type();
            u32 init = kNullId;
            if (match(TokKind::Equals)) {
                TailRec it;
                it.kind = TailKind::Bind;
                it.a = parse_value();
                init = m_.add_tail(it);
            } else if (at(TokKind::LBrace) || at(TokKind::LBracket)) {
                ValueRec vr;
                vr.kind = ValueKind::Container;
                vr.payload = parse_body_container();
                TailRec it;
                it.kind = TailKind::Bare;
                it.a = m_.add_value(vr);
                init = m_.add_tail(it);
            } else if (at(TokKind::FatArrow)) {
                TailRec it;
                it.kind = TailKind::Body;
                it.a = parse_body();
                init = m_.add_tail(it);
            }
            TailRec tr;
            tr.kind = TailKind::Typed;
            tr.a = typ;
            tr.b = init;
            return m_.add_tail(tr);
        }
        if (match(TokKind::Equals)) {
            TailRec tr;
            tr.kind = TailKind::Bind;
            tr.a = parse_value();
            return m_.add_tail(tr);
        }
        if (match(TokKind::LArrow)) {
            TailRec tr;
            tr.kind = TailKind::In;
            tr.a = parse_value();
            return m_.add_tail(tr);
        }
        if (match(TokKind::RArrow)) {
            std::vector<u32> targets;
            u32 blk = kNullId;
            if (at(TokKind::LBracket)) {
                u32 lst = parse_container(ContainerKind::Bracket, ContainerRole::List, false);
                const auto& lc = m_.containers[lst];
                for (u32 i = 0; i < lc.entries_cnt; ++i) {
                    u32 rid = entry_as_ref(m_.chld[lc.entries_off + i]);
                    if (rid == kNullId) {
                        diags_.error("E0112", "`-> [...]` targets must be references", cur().line, lex_.token_col(cur()));
                    } else {
                        targets.push_back(rid);
                    }
                }
            } else if (is_ref_start(cur())) {
                targets.push_back(parse_ref());
            }
            if (at(TokKind::LBrace)) {
                blk = parse_container(ContainerKind::Brace, ContainerRole::Block, false);
            }
            if (targets.empty() && blk == kNullId) {
                diags_.error("E0116", "`->` needs a target or a payload block", cur().line, lex_.token_col(cur()));
            }
            auto [off, cnt] = m_.push_chld(targets);
            TailRec tr;
            tr.kind = TailKind::Out;
            tr.a = off;
            tr.b = cnt;
            tr.c = blk;
            return m_.add_tail(tr);
        }
        if (match(TokKind::BiArrow)) {
            TailRec tr;
            tr.kind = TailKind::InOut;
            tr.a = parse_ref();
            return m_.add_tail(tr);
        }
        if (at(TokKind::FatArrow)) {
            TailRec tr;
            tr.kind = TailKind::Body;
            tr.a = parse_body();
            return m_.add_tail(tr);
        }
        if (at(TokKind::LBrace)) {
            ValueRec vr;
            vr.kind = ValueKind::Container;
            vr.payload = parse_container(ContainerKind::Brace,
                                         has_head ? ContainerRole::Block : ContainerRole::Object, false);
            TailRec tr;
            tr.kind = TailKind::Bare;
            tr.a = m_.add_value(vr);
            return m_.add_tail(tr);
        }
        if (at(TokKind::LBracket)) {
            ValueRec vr;
            vr.kind = ValueKind::Container;
            vr.payload = parse_container(ContainerKind::Bracket, ContainerRole::List, false);
            TailRec tr;
            tr.kind = TailKind::Bare;
            tr.a = m_.add_value(vr);
            return m_.add_tail(tr);
        }
        if (!has_head && starts_value()) {
            TailRec tr;
            tr.kind = TailKind::Bare;
            tr.a = parse_value();
            return m_.add_tail(tr);
        }
        return kNullId;
    }

    u32 parse_body() {
        expect(TokKind::FatArrow, "`=>`");
        return parse_body_container();
    }

    u32 parse_body_container() {
        if (at(TokKind::LBracket)) return parse_container(ContainerKind::Bracket, ContainerRole::List, false);
        return parse_container(ContainerKind::Brace, ContainerRole::Block, false);
    }

    u32 entry_as_ref(u32 eid) const {
        const auto& e = m_.entries[eid];
        if (e.tail == kNullId && e.mounts_cnt == 0 && e.params == kNullId && e.typeargs_cnt == 0) {
            return e.head;
        }
        if (e.tail != kNullId && m_.tails[e.tail].kind == TailKind::Bare) {
            u32 vid = m_.tails[e.tail].a;
            if (vid != kNullId && m_.values[vid].kind == ValueKind::Ref) {
                return static_cast<u32>(m_.values[vid].payload);
            }
        }
        return kNullId;
    }

    bool starts_value() {
        const auto& t = cur();
        if (t.kind == TokKind::Int || t.kind == TokKind::Float || t.kind == TokKind::String ||
            t.kind == TokKind::LBrace || t.kind == TokKind::LBracket ||
            t.kind == TokKind::DollarLBrace || t.kind == TokKind::At) {
            return true;
        }
        if (t.kind == TokKind::Ident) return true;
        return is_ref_start(t);
    }

    u32 parse_container(ContainerKind kind, ContainerRole role, bool enter_meta) {
        DepthGuard dg(*this);
        const auto span_begin = mark();
        TokKind open_k = (kind == ContainerKind::Brace) ? TokKind::LBrace
                         : (kind == ContainerKind::Bracket) ? TokKind::LBracket : TokKind::LParen;
        TokKind close_k = (kind == ContainerKind::Brace) ? TokKind::RBrace
                          : (kind == ContainerKind::Bracket) ? TokKind::RBracket : TokKind::RParen;
        const char* open_s = (kind == ContainerKind::Brace) ? "`{`"
                             : (kind == ContainerKind::Bracket) ? "`[`" : "`(`";
        const char* close_s = (kind == ContainerKind::Brace) ? "`}`"
                              : (kind == ContainerKind::Bracket) ? "`]`" : "`)`";

        expect(open_k, open_s);
        u32 cid = m_.reserve_container();
        const size_t base = scratch_eids_.size();
        ScratchGuard sg{scratch_eids_, base};
        {
            MetaDepthGuard meta(*this, enter_meta);
            skip_seps();
            const bool vctx = role == ContainerRole::List;
            while (!at(close_k) && !at(TokKind::Eof)) {
                scratch_eids_.push_back(parse_entry(vctx));
                if (match(TokKind::Comma) || at(TokKind::Newline)) {
                    skip_seps();
                    continue;
                }
                break;
            }
            expect(close_k, close_s);
        }

        const std::span<const u32> eids(scratch_eids_.data() + base, scratch_eids_.size() - base);
        if (kind == ContainerKind::Brace) check_members(eids);
        if (role == ContainerRole::Bag) {
            for (u32 id : eids) {
                const auto& e = m_.entries[id];
                if (e.head == kNullId) {
                    diags_.error("E0126", "a metadata bag is a member map; entries must be named",
                                 cur().line, lex_.token_col(cur()));
                    continue;
                }
                if (e.tail != kNullId) {
                    TailKind tk = m_.tails[e.tail].kind;
                    if (tk != TailKind::Bind && tk != TailKind::Typed) {
                        diags_.error("E0126", "a metadata bag member must be `name = value` or `name : Type`",
                                     cur().line, lex_.token_col(cur()));
                    }
                }
            }
        }

        u32 off = 0, cnt = 0;
        if (!eids.empty()) {
            off = static_cast<u32>(m_.chld.size());
            m_.chld.insert(m_.chld.end(), eids.begin(), eids.end());
            cnt = static_cast<u32>(eids.size());
        }
        m_.containers[cid].kind = kind;
        m_.containers[cid].role = role;
        m_.containers[cid].entries_off = off;
        m_.containers[cid].entries_cnt = cnt;
        m_.containers[cid].span = span_from(span_begin);
        return cid;
    }

    u32 parse_ref() {
        const auto span_begin = mark();
        RefScope scope = RefScope::None;
        u32 up_levels = 0;
        if (at(TokKind::Slash)) {
            scope = RefScope::Abs;
            advance();
        } else if (at(TokKind::Dot) && peek().kind == TokKind::Slash) {
            scope = RefScope::RelSelf;
            advance();
            advance();
        } else if (at(TokKind::DotDot) && peek().kind == TokKind::Slash) {
            scope = RefScope::RelParent;
            while (at(TokKind::DotDot) && peek().kind == TokKind::Slash) {
                ++up_levels;
                advance();
                advance();
            }
        } else if (at(TokKind::DotDot)) {
            scope = RefScope::Outer;
            advance();
        } else if (at(TokKind::Dot)) {
            scope = RefScope::Self;
            advance();
        }

        const u32 first_part = parse_seg(PartSep::First);
        u32 off = 0, cnt = 0;
        const bool has_more = (scope == RefScope::Self || scope == RefScope::Outer)
                                  ? at(TokKind::Dot)
                                  : (at(TokKind::Slash) || at(TokKind::Dot));
        if (!has_more) {
            off = static_cast<u32>(m_.chld.size());
            m_.chld.push_back(first_part);
            cnt = 1;
        } else {
            const size_t base = scratch_pids_.size();
            ScratchGuard sg{scratch_pids_, base};
            scratch_pids_.push_back(first_part);
            if (scope == RefScope::Self || scope == RefScope::Outer) {
                while (match(TokKind::Dot)) {
                    scratch_pids_.push_back(parse_seg(PartSep::Dot));
                }
            } else {
                while (at(TokKind::Slash) || at(TokKind::Dot)) {
                    PartSep sep = at(TokKind::Slash) ? PartSep::Slash : PartSep::Dot;
                    advance();
                    scratch_pids_.push_back(parse_seg(sep));
                }
            }
            off = static_cast<u32>(m_.chld.size());
            m_.chld.insert(m_.chld.end(), scratch_pids_.begin() + static_cast<std::ptrdiff_t>(base),
                           scratch_pids_.end());
            cnt = static_cast<u32>(scratch_pids_.size() - base);
        }
        RefRec rr;
        rr.scope = scope;
        rr.parts_off = off;
        rr.parts_cnt = cnt;
        rr.up_levels = up_levels;
        rr.span = span_from(span_begin);
        return m_.add_ref(rr);
    }

    u32 parse_seg(PartSep sep) {
        PartRec pr;
        pr.sep = sep;
        if (at(TokKind::Hash)) {
            const detail::FastToken hash = cur();
            advance();
            if (at(TokKind::Bang)) throw make_error("E0132", "use `#[!name]` to mount a metadata reference", hash);
            const detail::FastToken it = expect_tok(TokKind::Int, "a list index after `#`");
            pr.name = 0;
            pr.quoted = false;
            const auto txt = lex_.raw_text(it);
            if (hash.offset + hash.length != it.offset ||
                txt.find_first_not_of("0123456789") != std::string_view::npos ||
                (txt.size() > 1 && txt[0] == '0') ||
                it.int_val < 0 || static_cast<u64>(it.int_val) >= kNoOrdinal) {
                throw make_error("E0108", "expected a nonnegative decimal list index below 4294967295", it);
            }
            pr.ordinal = static_cast<u32>(it.int_val);
            return m_.add_part(pr);
        }
        const auto& t = cur();
        if (t.kind == TokKind::Ident) {
            pr.name = m_.intern_string(lex_.raw_text(t));
            pr.quoted = false;
            advance();
        } else if (t.kind == TokKind::QIdent) {
            pr.name = m_.intern_string(lex_.str_value(t));
            pr.quoted = true;
            advance();
        } else {
            throw make_error("E0101", "expected a name or `#N`", t);
        }
        if (at(TokKind::Hash) && !at_annotation())
            throw make_error("E0108", "list indices must be separate path segments; use `.#N`", cur());
        return m_.add_part(pr);
    }

    u32 parse_type() {
        DepthGuard dg(*this);
        const auto begin = mark();
        const size_t first = m_.types.size();
        u32 id = parse_type_impl();
        u32 sp = span_from(begin);
        for (size_t i = first; i < m_.types.size(); ++i) {
            if (m_.types[i].span == 0) m_.types[i].span = sp;
        }
        return id;
    }

    u32 parse_type_impl() {
        u32 typ = parse_type_atom();
        while (match(TokKind::LAngle)) {
            auto args = parse_type_argv(TokKind::RAngle);
            expect(TokKind::RAngle, "`>`");
            auto [off, cnt] = m_.push_chld(args);
            TypeRec tr;
            tr.kind = TypeKind::Apply;
            tr.a = typ;
            tr.b = off;
            tr.c = cnt;
            typ = m_.add_type(tr);
        }
        return typ;
    }

    std::vector<u32> parse_type_args() {
        expect(TokKind::LAngle, "`<`");
        auto args = parse_type_argv(TokKind::RAngle);
        expect(TokKind::RAngle, "`>`");
        return args;
    }

    std::vector<u32> parse_type_argv(TokKind close_k) {
        std::vector<u32> args;
        if (!at(close_k)) {
            args.push_back(parse_type_arg());
            while (match(TokKind::Comma)) {
                if (at(close_k)) break;
                args.push_back(parse_type_arg());
            }
        }
        return args;
    }

    u32 parse_type_arg() {
        DepthGuard dg(*this);
        if ((cur().kind == TokKind::Ident || cur().kind == TokKind::QIdent) &&
            peek().kind == TokKind::Colon) {
            throw make_error("E0113", "type arguments are separated by commas; `K: V` bounds are reserved", cur());
        }
        return parse_type();
    }

    u32 parse_type_atom() {
        if (match(TokKind::LBracket)) {
            u32 elem = parse_type();
            if (at(TokKind::LBrace) && looks_like_columns()) {
                auto names = parse_columns();
                auto [off, cnt] = m_.push_chld(names);
                TypeRec cr;
                cr.kind = TypeKind::Columns;
                cr.a = elem;
                cr.b = off;
                cr.c = cnt;
                elem = m_.add_type(cr);
            }
            expect(TokKind::RBracket, "`]`");
            u32 len = 0;
            if (at(TokKind::LBracket) && peek().kind == TokKind::Int && peek(2).kind == TokKind::RBracket) {
                advance();
                if (cur().int_val < 0 || static_cast<u64>(cur().int_val) > UINT32_MAX) {
                    throw make_error("E0108", "sequence length out of unsigned 32-bit range", cur());
                }
                len = static_cast<u32>(cur().int_val);
                advance();
                expect(TokKind::RBracket, "`]`");
            }
            TypeRec sr;
            sr.kind = TypeKind::Seq;
            sr.a = elem;
            sr.b = len;
            return m_.add_type(sr);
        }
        if (match(TokKind::LParen)) {
            std::vector<u32> params;
            if (!at(TokKind::RParen)) {
                params.push_back(parse_type());
                while (match(TokKind::Comma)) {
                    params.push_back(parse_type());
                }
            }
            expect(TokKind::RParen, "`)`");
            u32 ret = kNullId;
            if (match(TokKind::RArrow)) {
                ret = parse_type();
            }
            auto [off, cnt] = m_.push_chld(params);
            TypeRec fr;
            fr.kind = TypeKind::Function;
            fr.a = off;
            fr.b = cnt;
            fr.c = ret;
            return m_.add_type(fr);
        }
        TypeRec nr;
        nr.kind = TypeKind::Named;
        nr.a = parse_ref();
        return m_.add_type(nr);
    }

    bool looks_like_columns() {
        const auto saved = lex_.save();
        const size_t saved_diags = diags_.items.size();
        bool ok = false;
        try {
            expect(TokKind::LBrace, "`{`");
            if (cur().kind == TokKind::Ident || cur().kind == TokKind::QIdent) {
                advance();
                while (match(TokKind::Comma)) {
                    if (at(TokKind::RBrace)) break;
                    if (cur().kind != TokKind::Ident && cur().kind != TokKind::QIdent) {
                        lex_.restore(saved);
                        diags_.items.resize(saved_diags);
                        return false;
                    }
                    advance();
                }
                ok = at(TokKind::RBrace);
            }
        } catch (const ParseError&) {
            ok = false;
        }
        lex_.restore(saved);
        diags_.items.resize(saved_diags);
        return ok;
    }

    std::vector<u32> parse_columns() {
        expect(TokKind::LBrace, "`{`");
        std::vector<u32> names;
        if (!at(TokKind::RBrace)) {
            auto push_name = [&]() {
                const auto& t = cur();
                names.push_back(m_.intern_string(t.kind == TokKind::QIdent ? lex_.str_value(t) : lex_.raw_text(t)));
                advance();
            };
            push_name();
            while (match(TokKind::Comma)) {
                if (at(TokKind::RBrace)) break;
                push_name();
            }
        }
        expect(TokKind::RBrace, "`}`");
        return names;
    }

    u32 parse_value() {
        DepthGuard dg(*this);
        const auto begin = mark();
        const size_t first = m_.values.size();
        u32 id = parse_value_impl();
        u32 sp = span_from(begin);
        for (size_t i = first; i < m_.values.size(); ++i) {
            if (m_.values[i].span == 0) m_.values[i].span = sp;
        }
        return id;
    }

    u32 parse_value_impl() {
        const auto& t = cur();
        if (t.kind == TokKind::Int) {
            i64 v = t.int_val;
            advance();
            ValueRec vr;
            vr.kind = ValueKind::Int;
            vr.payload = static_cast<u64>(v);
            return m_.add_value(vr);
        }
        if (t.kind == TokKind::Float) {
            double v = t.float_val;
            advance();
            ValueRec vr;
            if (std::isinf(v)) {
                vr.kind = (v < 0) ? ValueKind::NegInf : ValueKind::Inf;
            } else {
                if (v == 0.0) v = 0.0;
                vr.kind = ValueKind::Float;
                vr.payload = std::bit_cast<u64>(v);
            }
            return m_.add_value(vr);
        }
        if (t.kind == TokKind::String) {
            u32 sid = m_.intern_string(lex_.str_value(t));
            advance();
            ValueRec vr;
            vr.kind = ValueKind::String;
            vr.payload = sid;
            return m_.add_value(vr);
        }
        if (t.kind == TokKind::Ident) {
            const auto txt = lex_.raw_text(t);
            if (txt == "nan") {
                advance();
                ValueRec vr;
                vr.kind = ValueKind::NaN;
                return m_.add_value(vr);
            }
            if (txt == "inf") {
                advance();
                ValueRec vr;
                vr.kind = ValueKind::Inf;
                return m_.add_value(vr);
            }
        }
        if (at_annotation()) {
            auto prefix = parse_prefix_decorators();
            if (!is_ref_start(cur())) {
                diags_.error("E0133", "value-position decorator requires an inline Entry call", cur().line, lex_.token_col(cur()));
                return parse_value();
            }
            return parse_ref_or_entry_value(prefix);
        }
        if (t.kind == TokKind::DollarLBrace) {
            advance();
            u32 rid = parse_ref();
            expect(TokKind::RBrace, "`}`");
            ValueRec vr;
            vr.kind = ValueKind::Eval;
            vr.payload = rid;
            return m_.add_value(vr);
        }
        if (t.kind == TokKind::At) {
            const auto span_begin = mark();
            const auto raw = lex_.raw_text(t);
            std::string_view body = raw.starts_with('@') ? raw.substr(1) : raw;
            advance();
            DataRefRec dr;
            if (!body.empty()) {
                size_t dpos = body.size() > 1 ? body.find('#', body.front() == '#' ? 1 : 0)
                                              : std::string_view::npos;
                std::string_view loc = (dpos == std::string_view::npos) ? body : body.substr(0, dpos);
                dr.locator = m_.intern_string(loc);
                if (dpos != std::string_view::npos && dpos + 1 < body.size()) {
                    std::string_view dig = body.substr(dpos + 1);
                    const size_t colon = dig.find(':');
                    if (colon != std::string_view::npos) {
                        dr.digest_algo = m_.intern_string(dig.substr(0, colon));
                        dr.digest_hex = m_.intern_string(dig.substr(colon + 1));
                    } else {
                        dr.digest_hex = m_.intern_string(dig);
                    }
                }
            } else if (cur().kind == TokKind::String) {
                dr.locator = m_.intern_string(lex_.str_value(cur()));
                advance();
            } else {
                throw make_error("E0132", "expected raw data reference after `@`", t);
            }
            if (cur().kind == TokKind::LBracket) {
                advance();
                std::string sub;
                while (cur().kind != TokKind::RBracket && cur().kind != TokKind::Eof) {
                    sub += lex_.raw_text(cur());
                    advance();
                }
                if (cur().kind != TokKind::RBracket || sub.empty()) {
                    throw make_error("E0132", "expected non-empty sub-entry inside `[...]` in data reference", cur());
                }
                advance();
                std::string full_loc = std::string(m_.str(dr.locator)) + "[" + sub + "]";
                dr.locator = m_.intern_string(full_loc);
            }
            if (cur().kind == TokKind::LParen) {
                dr.params = parse_container(ContainerKind::Paren, ContainerRole::Params, false);
            }
            if (dr.digest_hex == 0 && cur().kind == TokKind::Hash) {
                advance();
                std::string dig;
                while (cur().kind == TokKind::Ident || cur().kind == TokKind::Int ||
                       cur().kind == TokKind::Colon) {
                    if (!dig.empty() && cur().kind != TokKind::Colon &&
                        dig.back() != ':') {
                        break;
                    }
                    dig += lex_.raw_text(cur());
                    advance();
                }
                if (dig.empty()) {
                    throw make_error("E0132", "expected digest after `#` in data reference", cur());
                }
                const size_t colon = dig.find(':');
                if (colon != std::string::npos) {
                    dr.digest_algo = m_.intern_string(std::string_view(dig).substr(0, colon));
                    dr.digest_hex = m_.intern_string(std::string_view(dig).substr(colon + 1));
                } else {
                    dr.digest_hex = m_.intern_string(dig);
                }
            }
            dr.span = span_from(span_begin);
            ValueRec vr;
            vr.kind = ValueKind::DataRef;
            vr.payload = m_.add_data_ref(dr);
            vr.span = dr.span;
            return m_.add_value(vr);
        }
        if (t.kind == TokKind::LBrace) {
            ValueRec vr;
            vr.kind = ValueKind::Container;
            vr.payload = parse_container(ContainerKind::Brace, ContainerRole::Object, false);
            return m_.add_value(vr);
        }
        if (t.kind == TokKind::LBracket) {
            ValueRec vr;
            vr.kind = ValueKind::Container;
            vr.payload = parse_container(ContainerKind::Bracket, ContainerRole::List, false);
            return m_.add_value(vr);
        }
        if (is_ref_start(t)) {
            return parse_ref_or_entry_value({});
        }
        throw make_error("E0101", "expected a value, found `" + std::string(lex_.raw_text(t)) + "`", t);
    }

    u32 parse_ref_or_entry_value(const std::vector<u32>& mounts) {
        u32 head = parse_ref();
        std::vector<u32> typeargs;
        if (at(TokKind::LAngle)) {
            typeargs = parse_type_args();
        }
        if (at(TokKind::LBrace) || at(TokKind::LBracket) || at(TokKind::LParen)) {
            u32 eid = m_.reserve_entry();
            u32 params = kNullId;
            u32 tail = kNullId;
            if (at(TokKind::LBrace)) {
                ValueRec cv;
                cv.kind = ValueKind::Container;
                cv.payload = parse_container(ContainerKind::Brace, ContainerRole::Object, false);
                TailRec tr;
                tr.kind = TailKind::Bare;
                tr.a = m_.add_value(cv);
                tail = m_.add_tail(tr);
            } else if (at(TokKind::LBracket)) {
                ValueRec cv;
                cv.kind = ValueKind::Container;
                cv.payload = parse_container(ContainerKind::Bracket, ContainerRole::List, false);
                TailRec tr;
                tr.kind = TailKind::Bare;
                tr.a = m_.add_value(cv);
                tail = m_.add_tail(tr);
            } else {
                params = parse_container(ContainerKind::Paren, ContainerRole::Params, false);
            }
            auto [toff, tcnt] = typeargs.empty() ? std::pair<u32, u32>{0u, 0u} : m_.push_chld(typeargs);
            auto [moff, mcnt] = mounts.empty() ? std::pair<u32, u32>{0u, 0u} : m_.push_chld(mounts);
            auto& er = m_.entries[eid];
            er.head = head;
            er.typeargs_off = toff;
            er.typeargs_cnt = tcnt;
            er.params = params;
            er.tail = tail;
            er.mounts_off = moff;
            er.mounts_cnt = mcnt;
            ValueRec vr;
            vr.kind = ValueKind::Entry;
            vr.payload = eid;
            return m_.add_value(vr);
        }
        if (!mounts.empty()) {
            diags_.error("E0133", "a bare reference in value position cannot carry decorators", cur().line, lex_.token_col(cur()));
        }
        if (!typeargs.empty()) {
            throw make_error("E0102", "a type application in value position needs a payload", cur());
        }
        ValueRec vr;
        vr.kind = ValueKind::Ref;
        vr.payload = head;
        return m_.add_value(vr);
    }

    // Restore state during unwinding without rethrowing at each recursive level on Windows.
    struct MetaDepthGuard {
        Parser& p;
        u32 previous;
        MetaDepthGuard(Parser& parser, bool enter) noexcept : p(parser), previous(parser.in_meta_depth_) {
            if (enter) ++p.in_meta_depth_;
        }
        ~MetaDepthGuard() { p.in_meta_depth_ = previous; }
    };

    struct DepthGuard {
        Parser& p;
        explicit DepthGuard(Parser& parser) : p(parser) {
            if (p.depth_ >= kMaxDepth) {
                throw p.make_error("E0199", "maximum nesting depth exceeded", p.cur());
            }
            ++p.depth_;
        }
        ~DepthGuard() { --p.depth_; }
    };
    static constexpr u32 kMaxDepth = 512;

    detail::StreamLexer& lex_;
    Model& m_;
    Diags& diags_;
    u32 in_meta_depth_ = 0;
    std::vector<u32> member_seen_;
    u32 member_scope_ = 0;
    u32 depth_ = 0;
    std::vector<u32> scratch_eids_;
    std::vector<u32> scratch_pids_;
};

}  // namespace

ParseResult parse_text(std::string_view src) {
    ParseResult res;
    res.model.source.assign(src.data(), src.size());
    detail::StreamLexer lex(src, res.diags);
    Parser p(lex, res.model, res.diags);
    p.parse_document();
    if (res.model.entries.size() > 256 || res.model.entries.capacity() > 256) {
        res.model.trim_storage();
    }
    return res;
}

}  // namespace vsl::text
