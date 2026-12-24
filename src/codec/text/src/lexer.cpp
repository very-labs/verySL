#include "vsl/text/lexer.hpp"

#include <charconv>
#include <cmath>
#include <cstdlib>
#include <iterator>
#include <limits>

namespace vsl::text {

namespace {

bool is_digit(char c) { return c >= '0' && c <= '9'; }
bool is_alpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool is_hex(char c) {
    return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

u32 hex_val(char c) {
    if (c >= '0' && c <= '9') return static_cast<u32>(c - '0');
    if (c >= 'a' && c <= 'f') return static_cast<u32>(10 + c - 'a');
    return static_cast<u32>(10 + c - 'A');
}

void append_utf8(std::string& out, u32 cp) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

bool is_continuation(TokKind k) {
    switch (k) {
        case TokKind::Colon:
        case TokKind::Equals:
        case TokKind::LArrow:
        case TokKind::RArrow:
        case TokKind::BiArrow:
        case TokKind::FatArrow:
        case TokKind::Comma:
        case TokKind::Dot:
        case TokKind::DotDot:
        case TokKind::Slash:
            return true;
        default:
            return false;
    }
}

bool is_reserved_char(char c) {
    switch (c) {
        case '+': case '*': case '%': case '&': case '|':
        case '^': case '~': case '?': case '$':
            return true;
        default:
            return false;
    }
}

class Lexer {
public:
    explicit Lexer(std::string_view src, size_t start_offset = 0, u32 start_line = 1,
                   u32 start_angle_depth = 0, bool start_has_prev = false,
                   TokKind start_prev_kind = TokKind::Eof)
        : src_(src), i_(start_offset), line_(start_line), angle_depth_(start_angle_depth),
          has_prev_(start_has_prev), prev_kind_(start_prev_kind) {}

    LexResult run() {
        if (i_ == 0 && src_.size() >= 3 &&
            static_cast<u8>(src_[0]) == 0xEF &&
            static_cast<u8>(src_[1]) == 0xBB &&
            static_cast<u8>(src_[2]) == 0xBF) {
            i_ = 3;
        }
        record_line_snapshot();
        while (i_ < src_.size()) {
            char ch = peek();
            if (ch == ' ' || ch == '\t') {
                adv();
                continue;
            }
            if (ch == '\r') {
                adv();
                if (peek() == '\n') {
                    adv();
                    add_newline("\n");
                    line_has_code_ = false;
                    record_line_snapshot();
                }
                continue;
            }
            if (ch == '\n') {
                adv();
                add_newline("\n");
                line_has_code_ = false;
                record_line_snapshot();
                continue;
            }
            if (ch == ';') {
                adv();
                add_newline(";");
                continue;
            }
            if (ch == '/' && peek(1) == '/') {
                u32 cl = line_, cc = col_;
                size_t cstart = i_;
                while (i_ < src_.size() && peek() != '\n' && peek() != '\r') adv();
                CommentTrivia ct;
                ct.line = cl;
                ct.col = cc;
                ct.offset = static_cast<u32>(cstart);
                ct.length = static_cast<u32>(i_ - cstart);
                ct.standalone = !line_has_code_;
                ct.text = std::string(src_.substr(cstart, i_ - cstart));
                res_.comments.push_back(std::move(ct));
                continue;
            }
            line_has_code_ = true;
            if (ch == '/' && peek(1) == '*') {
                res_.diags.error("E0005", "block comments are not part of verySL", line_, col_);
                adv(2);
                while (i_ < src_.size() && !(peek() == '*' && peek(1) == '/')) adv();
                adv(2);
                continue;
            }
            if (ch == '`') {
                read_qident();
                continue;
            }
            if (ch == '"' || ch == '\'') {
                read_string(ch);
                continue;
            }
            if (is_digit(ch)) {
                read_number();
                continue;
            }
            if (ch == '-' && (is_digit(peek(1)) ||
                              (starts_with("-inf") &&
                               !(is_alpha(peek(4)) || is_digit(peek(4)) || peek(4) == '_')))) {
                read_number();
                continue;
            }
            if (is_alpha(ch) || ch == '_') {
                u32 sl = line_, sc = col_;
                size_t start = i_;
                while (i_ < src_.size() && (is_alpha(peek()) || is_digit(peek()) || peek() == '_')) {
                    adv();
                }
                std::string text(src_.substr(start, i_ - start));
                Token t;
                t.kind = TokKind::Ident;
                t.text = text;
                t.str_val = text;
                t.line = sl;
                t.col = sc;
                t.offset = static_cast<u32>(start);
                t.length = static_cast<u32>(i_ - start);
                push(std::move(t));
                continue;
            }
            read_symbol();
        }
        if (angle_depth_ > 0) {
            res_.diags.error("E0103", "unterminated type argument list `<...>`", line_, col_);
        }
        Token eof;
        eof.kind = TokKind::Eof;
        eof.line = line_;
        eof.col = col_;
        eof.offset = static_cast<u32>(i_);
        res_.tokens.push_back(std::move(eof));
        return std::move(res_);
    }

private:
    void record_line_snapshot() {
        LineSnapshot ls;
        ls.line = line_;
        ls.offset = static_cast<u32>(i_);
        ls.angle_depth = angle_depth_;
        ls.has_prev = has_prev_;
        ls.prev_kind = prev_kind_;
        ls.token_index = res_.tokens.size();
        ls.comment_index = res_.comments.size();
        res_.line_snapshots.push_back(ls);
    }

    char peek(size_t k = 0) const {
        return (i_ + k < src_.size()) ? src_[i_ + k] : '\0';
    }

    bool starts_with(std::string_view p) const {
        return src_.substr(i_, p.size()) == p;
    }

    char adv() {
        if (i_ >= src_.size()) return '\0';
        char c = src_[i_++];
        if (c == '\n') {
            ++line_;
            col_ = 1;
        } else {
            ++col_;
        }
        return c;
    }

    void adv(size_t n) {
        for (size_t k = 0; k < n && i_ < src_.size(); ++k) adv();
    }

    void push(Token t) {
        if (t.kind != TokKind::Newline) {
            has_prev_ = true;
            prev_kind_ = t.kind;
        }
        res_.tokens.push_back(std::move(t));
    }

    void add_simple(TokKind k, std::string text, u32 sl, u32 sc, size_t start) {
        Token t;
        t.kind = k;
        t.text = std::move(text);
        t.line = sl;
        t.col = sc;
        t.offset = static_cast<u32>(start);
        t.length = static_cast<u32>(i_ - start);
        push(std::move(t));
    }

    void add_newline(const char* text) {
        if (angle_depth_ > 0) return;
        if (has_prev_ && is_continuation(prev_kind_)) return;
        if (!res_.tokens.empty() && res_.tokens.back().kind == TokKind::Newline) return;
        Token t;
        t.kind = TokKind::Newline;
        t.text = text;
        t.line = line_;
        t.col = col_;
        t.offset = static_cast<u32>(i_);
        t.length = 1;
        push(std::move(t));
    }

    void read_symbol() {
        u32 sl = line_, sc = col_;
        size_t start = i_;
        char ch = peek();
        char nxt = peek(1);

        if (ch == '<') {
            if (nxt == '-' && peek(2) == '>') {
                adv(3); add_simple(TokKind::BiArrow, "<->", sl, sc, start); return;
            }
            if (nxt == '-') {
                adv(2); add_simple(TokKind::LArrow, "<-", sl, sc, start); return;
            }
            if (nxt == '=') {
                adv(2);
                res_.diags.error("E0006", "the `<=` operator is reserved in verySL", sl, sc);
                add_simple(TokKind::Reserved, "<=", sl, sc, start);
                return;
            }
            adv();
            ++angle_depth_;
            add_simple(TokKind::LAngle, "<", sl, sc, start);
            return;
        }
        if (ch == '>') {
            adv();
            if (angle_depth_ > 0) --angle_depth_;
            add_simple(TokKind::RAngle, ">", sl, sc, start);
            return;
        }
        if (ch == '=') {
            if (nxt == '>') {
                adv(2); add_simple(TokKind::FatArrow, "=>", sl, sc, start); return;
            }
            if (nxt == '=') {
                adv(2);
                res_.diags.error("E0006", "the `==` operator is reserved", sl, sc);
                add_simple(TokKind::Reserved, "==", sl, sc, start);
                return;
            }
            adv(); add_simple(TokKind::Equals, "=", sl, sc, start); return;
        }
        if (ch == '-') {
            if (nxt == '>') {
                adv(2); add_simple(TokKind::RArrow, "->", sl, sc, start); return;
            }
            adv();
            res_.diags.error("E0006", "the `-` operator is reserved", sl, sc);
            add_simple(TokKind::Reserved, "-", sl, sc, start);
            return;
        }
        if (ch == '$') {
            if (nxt == '{') {
                adv(2);
                add_simple(TokKind::DollarLBrace, "${", sl, sc, start);
                return;
            }
            adv();
            res_.diags.error("E0006", "the `$` character is reserved; use `${ref}` for eval", sl, sc);
            add_simple(TokKind::Reserved, "$", sl, sc, start);
            return;
        }
        if (is_reserved_char(ch)) {
            adv();
            res_.diags.error("E0006", std::string("the `") + ch + "` character is reserved", sl, sc);
            add_simple(TokKind::Reserved, std::string(1, ch), sl, sc, start);
            return;
        }
        if (ch == '.') {
            if (nxt == '.') {
                if (peek(2) == '.') {
                    std::string dots;
                    while (peek() == '.') dots.push_back(adv());
                    res_.diags.error("E0115", "`" + dots + "` is illegal; use `..P` or `../../P`", sl, sc);
                    add_simple(TokKind::Error, dots, sl, sc, start);
                    return;
                }
                adv(2); add_simple(TokKind::DotDot, "..", sl, sc, start); return;
            }
            if (is_digit(nxt)) {
                res_.diags.error("E0108", "a float cannot start with `.`; write `0.5`", sl, sc);
            }
            adv(); add_simple(TokKind::Dot, ".", sl, sc, start); return;
        }
        switch (ch) {
            case '{': adv(); add_simple(TokKind::LBrace, "{", sl, sc, start); return;
            case '}': adv(); add_simple(TokKind::RBrace, "}", sl, sc, start); return;
            case '[': adv(); add_simple(TokKind::LBracket, "[", sl, sc, start); return;
            case ']': adv(); add_simple(TokKind::RBracket, "]", sl, sc, start); return;
            case '(': adv(); add_simple(TokKind::LParen, "(", sl, sc, start); return;
            case ')': adv(); add_simple(TokKind::RParen, ")", sl, sc, start); return;
            case ':': adv(); add_simple(TokKind::Colon, ":", sl, sc, start); return;
            case ',': adv(); add_simple(TokKind::Comma, ",", sl, sc, start); return;
            case '/': adv(); add_simple(TokKind::Slash, "/", sl, sc, start); return;
            case '#': adv(); add_simple(TokKind::Hash, "#", sl, sc, start); return;
            case '@': {
                adv();
                if (peek() == '"' || peek() == '\'') {
                    add_simple(TokKind::At, "@", sl, sc, start);
                    return;
                }
                std::string body;
                auto is_data_ref_ch = [](char c) {
                    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                           (c >= '0' && c <= '9') || c == '_' || c == '.' ||
                           c == ':' || c == '/' || c == '#' || c == '-';
                };
                while (is_data_ref_ch(peek())) body.push_back(adv());
                Token tok;
                tok.kind = TokKind::At;
                tok.text = "@" + body;
                tok.str_val = std::move(body);
                tok.line = sl;
                tok.col = sc;
                tok.offset = static_cast<u32>(start);
                tok.length = static_cast<u32>(i_ - start);
                res_.tokens.push_back(std::move(tok));
                return;
            }
            case '!': adv(); add_simple(TokKind::Bang, "!", sl, sc, start); return;
            default:
                adv();
                res_.diags.error("E0005", std::string("illegal character `") + ch + "`", sl, sc);
                add_simple(TokKind::Error, std::string(1, ch), sl, sc, start);
                return;
        }
    }

    void read_number() {
        u32 sl = line_, sc = col_;
        size_t start = i_;
        bool neg = false;
        if (peek() == '-') {
            neg = true;
            adv();
        }
        if (starts_with("inf")) {
            adv(3);
            Token t;
            t.kind = TokKind::Float;
            t.text = std::string(src_.substr(start, i_ - start));
            t.float_val = neg ? -std::numeric_limits<double>::infinity()
                              : std::numeric_limits<double>::infinity();
            t.line = sl; t.col = sc; t.offset = static_cast<u32>(start);
            t.length = static_cast<u32>(i_ - start);
            push(std::move(t));
            return;
        }
        if (peek() == '0' && (peek(1) == 'x' || peek(1) == 'X')) {
            adv(2);
            std::string hex;
            while (is_hex(peek())) hex.push_back(adv());
            if (hex.empty()) {
                res_.diags.error("E0108", "hex literal needs at least one digit", sl, sc);
            }
            i64 val = 0;
            if (!hex.empty()) {
                errno = 0;
                u64 u = std::strtoull(hex.c_str(), nullptr, 16);
                if (errno == ERANGE) {
                    res_.diags.error("E0108", "hex literal out of 64-bit range", sl, sc);
                }
                val = neg ? static_cast<i64>(0ull - u) : static_cast<i64>(u);
            }
            Token t;
            t.kind = TokKind::Int;
            t.text = std::string(src_.substr(start, i_ - start));
            t.int_val = val;
            t.line = sl; t.col = sc; t.offset = static_cast<u32>(start);
            t.length = static_cast<u32>(i_ - start);
            push(std::move(t));
            return;
        }
        std::string digits;
        while (is_digit(peek())) digits.push_back(adv());
        if (digits.size() > 1 && digits[0] == '0') {
            res_.diags.error("E0108", "leading zeros are not allowed", sl, sc);
        }
        bool is_float = false;
        if (peek() == '.' && is_digit(peek(1))) {
            is_float = true;
            digits.push_back(adv());
            while (is_digit(peek())) digits.push_back(adv());
        }
        if (peek() == 'e' || peek() == 'E') {
            size_t j = 1;
            if (peek(j) == '+' || peek(j) == '-') ++j;
            if (is_digit(peek(j))) {
                is_float = true;
                digits.push_back(adv());
                if (peek() == '+' || peek() == '-') digits.push_back(adv());
                while (is_digit(peek())) digits.push_back(adv());
            }
        }
        Token t;
        t.text = std::string(src_.substr(start, i_ - start));
        t.line = sl; t.col = sc; t.offset = static_cast<u32>(start);
        t.length = static_cast<u32>(i_ - start);
        if (is_float) {
            t.kind = TokKind::Float;
            double v = std::strtod(digits.c_str(), nullptr);
            t.float_val = neg ? -v : v;
        } else {
            t.kind = TokKind::Int;
            errno = 0;
            u64 u = std::strtoull(digits.c_str(), nullptr, 10);
            constexpr u64 kMaxPos = static_cast<u64>(INT64_MAX);
            constexpr u64 kMaxNeg = kMaxPos + 1ull;  // |INT64_MIN|
            if (errno == ERANGE || (!neg && u > kMaxPos) || (neg && u > kMaxNeg)) {
                res_.diags.error("E0108", "integer literal out of 64-bit signed range", sl, sc);
                t.int_val = neg ? INT64_MIN : INT64_MAX;
            } else {
                t.int_val = neg ? static_cast<i64>(0ull - u) : static_cast<i64>(u);
            }
        }
        push(std::move(t));
    }

    void read_qident() {
        u32 sl = line_, sc = col_;
        size_t start = i_;
        adv();
        std::string out;
        bool closed = false;
        while (i_ < src_.size()) {
            char c = peek();
            if (c == '\n') break;
            if (c == '`') {
                if (peek(1) == '`') {
                    adv(2);
                    out.push_back('`');
                    continue;
                }
                adv();
                closed = true;
                break;
            }
            out.push_back(adv());
        }
        if (!closed) res_.diags.error("E0107", "unterminated quoted identifier", sl, sc);
        if (out.empty()) res_.diags.error("E0107", "empty quoted identifier", sl, sc);
        Token t;
        t.kind = TokKind::QIdent;
        t.text = std::string(src_.substr(start, i_ - start));
        t.str_val = std::move(out);
        t.line = sl; t.col = sc; t.offset = static_cast<u32>(start);
        t.length = static_cast<u32>(i_ - start);
        push(std::move(t));
    }

    void read_string(char quote) {
        u32 sl = line_, sc = col_;
        size_t start = i_;
        size_t run = 0;
        while (peek(run) == quote) ++run;
        if (run >= 3) {
            read_fence(quote, run, start, sl, sc);
            return;
        }
        adv();
        std::string out;
        bool closed = false;
        while (i_ < src_.size()) {
            char c = peek();
            if (c == '\n') break;
            if (c == '\\') {
                adv();
                char esc = adv();
                switch (esc) {
                    case '\\': out.push_back('\\'); break;
                    case '"': out.push_back('"'); break;
                    case '\'': out.push_back('\''); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'x':
                    case 'u':
                    case 'U': {
                        size_t need = (esc == 'x') ? 2 : (esc == 'u' ? 4 : 8);
                        u32 cp = 0;
                        bool ok = true;
                        for (size_t k = 0; k < need; ++k) {
                            if (!is_hex(peek())) {
                                ok = false;
                                break;
                            }
                            cp = (cp << 4) | hex_val(adv());
                        }
                        if (!ok || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) {
                            res_.diags.error("E0002", std::string("invalid `\\") + esc + "` unicode/hex escape", line_, col_);
                        } else {
                            append_utf8(out, cp);
                        }
                        break;
                    }
                    default:
                        res_.diags.error("E0002", std::string("unknown escape `\\") + esc + "`", line_, col_);
                        out.push_back(esc);
                        break;
                }
                continue;
            }
            if (c == quote) {
                adv();
                closed = true;
                break;
            }
            out.push_back(adv());
        }
        if (!closed) res_.diags.error("E0003", "unterminated string literal", sl, sc);
        Token t;
        t.kind = TokKind::String;
        t.text = std::string(src_.substr(start, i_ - start));
        t.str_val = std::move(out);
        t.line = sl; t.col = sc; t.offset = static_cast<u32>(start);
        t.length = static_cast<u32>(i_ - start);
        push(std::move(t));
    }

    void read_fence(char quote, size_t run, size_t start, u32 sl, u32 sc) {
        adv(run);
        while (i_ < src_.size() && peek() != '\r' && peek() != '\n') adv();
        if (peek() == '\r') adv();
        if (peek() != '\n') {
            res_.diags.error("E0004", "fenced string must start with a newline after opening fence", sl, sc);
            add_simple(TokKind::String, std::string(src_.substr(start, i_ - start)), sl, sc, start);
            return;
        }
        adv();
        std::vector<std::string> lines;
        bool closed = false;
        std::string margin;
        std::string fence(run, quote);
        while (i_ < src_.size()) {
            std::string ln;
            while (i_ < src_.size() && peek() != '\n') {
                char c = adv();
                if (c != '\r') ln.push_back(c);
            }
            size_t first = ln.find_first_not_of(" \t");
            std::string lead = (first == std::string::npos) ? ln : ln.substr(0, first);
            std::string stripped = (first == std::string::npos) ? "" : ln.substr(first);
            if (stripped.rfind(fence, 0) == 0) {
                std::string rest = stripped.substr(run);
                if (rest.find_first_not_of(" \t") == std::string::npos) {
                    closed = true;
                    margin = lead;
                    break;
                }
            }
            lines.push_back(std::move(ln));
            if (peek() == '\n') adv();
        }
        if (!closed) res_.diags.error("E0003", "unterminated fenced string", sl, sc);
        std::string joined;
        for (size_t idx = 0; idx < lines.size(); ++idx) {
            if (idx > 0) joined.push_back('\n');
            const auto& ln = lines[idx];
            if (ln.find_first_not_of(" \t") == std::string::npos) {
                continue;
            }
            if (!margin.empty() && ln.rfind(margin, 0) == 0) {
                joined += ln.substr(margin.size());
            } else if (!margin.empty()) {
                res_.diags.error("E0004", "fenced string line does not start with closing margin", sl, sc);
                joined += ln;
            } else {
                joined += ln;
            }
        }
        Token t;
        t.kind = TokKind::String;
        t.text = std::string(src_.substr(start, i_ - start));
        t.str_val = std::move(joined);
        t.line = sl; t.col = sc; t.offset = static_cast<u32>(start);
        t.length = static_cast<u32>(i_ - start);
        push(std::move(t));
    }

    std::string_view src_;
    size_t i_ = 0;
    u32 line_ = 1;
    u32 col_ = 1;
    u32 angle_depth_ = 0;
    bool has_prev_ = false;
    TokKind prev_kind_ = TokKind::Eof;
    bool line_has_code_ = false;
    LexResult res_;
};

}  // namespace

LexResult tokenize(std::string_view src) {
    return Lexer(src).run();
}

namespace {

template <typename Prev>
LexResult rescan_impl(Prev& prev, std::string_view new_src, u32 changed_line, bool move_prefix) {
    if (changed_line <= 1 || prev.line_snapshots.empty()) {
        return tokenize(new_src);
    }
    const LineSnapshot* snap = nullptr;
    size_t snap_idx = 0;
    for (size_t idx = 0; idx < prev.line_snapshots.size(); ++idx) {
        if (prev.line_snapshots[idx].line == changed_line) {
            snap = &prev.line_snapshots[idx];
            snap_idx = idx;
            break;
        }
    }
    if (!snap || snap->offset > new_src.size()) {
        return tokenize(new_src);
    }
    LineSnapshot snap_copy = *snap;

    LexResult out;
    const size_t tok_n = snap_copy.token_index;
    const size_t cmt_n = snap_copy.comment_index;
    out.tokens.reserve(tok_n + 16);
    out.comments.reserve(cmt_n + 4);
    if (move_prefix) {
        std::move(prev.tokens.begin(), prev.tokens.begin() + static_cast<std::ptrdiff_t>(tok_n),
                  std::back_inserter(out.tokens));
        std::move(prev.comments.begin(), prev.comments.begin() + static_cast<std::ptrdiff_t>(cmt_n),
                  std::back_inserter(out.comments));
        std::move(prev.line_snapshots.begin(),
                  prev.line_snapshots.begin() + static_cast<std::ptrdiff_t>(snap_idx),
                  std::back_inserter(out.line_snapshots));
    } else {
        out.tokens.assign(prev.tokens.begin(),
                          prev.tokens.begin() + static_cast<std::ptrdiff_t>(tok_n));
        out.comments.assign(prev.comments.begin(),
                            prev.comments.begin() + static_cast<std::ptrdiff_t>(cmt_n));
        out.line_snapshots.assign(prev.line_snapshots.begin(),
                                  prev.line_snapshots.begin() + static_cast<std::ptrdiff_t>(snap_idx));
    }

    auto tail = Lexer(new_src, snap_copy.offset, snap_copy.line,
                      snap_copy.angle_depth, snap_copy.has_prev, snap_copy.prev_kind)
                    .run();

    size_t tok_base = out.tokens.size();
    size_t cmt_base = out.comments.size();
    size_t tail_tok_start = 0;
    if (!out.tokens.empty() && out.tokens.back().kind == TokKind::Newline &&
        !tail.tokens.empty() && tail.tokens.front().kind == TokKind::Newline) {
        tail_tok_start = 1;
    }
    out.tokens.insert(out.tokens.end(),
                      tail.tokens.begin() + static_cast<std::ptrdiff_t>(tail_tok_start),
                      tail.tokens.end());
    out.comments.insert(out.comments.end(), tail.comments.begin(), tail.comments.end());
    for (auto ls : tail.line_snapshots) {
        ls.token_index = (ls.token_index < tail_tok_start)
                             ? tok_base
                             : (tok_base + ls.token_index - tail_tok_start);
        ls.comment_index += cmt_base;
        out.line_snapshots.push_back(ls);
    }
    for (const auto& d : prev.diags.items) {
        if (d.line < snap_copy.line) out.diags.items.push_back(d);
    }
    for (auto& d : tail.diags.items) {
        out.diags.items.push_back(std::move(d));
    }
    return out;
}

}  // namespace

LexResult rescan_from_line(const LexResult& prev, std::string_view new_src, u32 changed_line) {
    return rescan_impl(prev, new_src, changed_line, false);
}

LexResult rescan_from_line(LexResult&& prev, std::string_view new_src, u32 changed_line) {
    return rescan_impl(prev, new_src, changed_line, true);
}

}  // namespace vsl::text
