#pragma once

#include "vsl/text/lexer.hpp"
#include "hal/scan_simd.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::text::detail {

constexpr u8 kCharIdentStart = 1u << 0;
constexpr u8 kCharIdentCont = 1u << 1;
constexpr u8 kCharDigit = 1u << 2;
constexpr u8 kCharHex = 1u << 3;

constexpr std::array<u8, 256> make_char_table() {
    std::array<u8, 256> t{};
    for (int c = 'a'; c <= 'z'; ++c) t[static_cast<size_t>(c)] |= kCharIdentStart | kCharIdentCont;
    for (int c = 'A'; c <= 'Z'; ++c) t[static_cast<size_t>(c)] |= kCharIdentStart | kCharIdentCont;
    t[static_cast<size_t>('_')] |= kCharIdentStart | kCharIdentCont;
    for (int c = '0'; c <= '9'; ++c) t[static_cast<size_t>(c)] |= kCharIdentCont | kCharDigit | kCharHex;
    for (int c = 'a'; c <= 'f'; ++c) t[static_cast<size_t>(c)] |= kCharHex;
    for (int c = 'A'; c <= 'F'; ++c) t[static_cast<size_t>(c)] |= kCharHex;
    return t;
}

inline constexpr auto kCharTable = make_char_table();

inline bool is_ident_start(char c) noexcept {
    return (kCharTable[static_cast<u8>(c)] & kCharIdentStart) != 0;
}

inline bool is_ident_cont(char c) noexcept {
    return (kCharTable[static_cast<u8>(c)] & kCharIdentCont) != 0;
}

inline bool is_digit(char c) noexcept {
    return (kCharTable[static_cast<u8>(c)] & kCharDigit) != 0;
}

inline bool is_hex(char c) noexcept {
    return (kCharTable[static_cast<u8>(c)] & kCharHex) != 0;
}

inline u32 hex_val(char c) noexcept {
    if (c >= '0' && c <= '9') return static_cast<u32>(c - '0');
    if (c >= 'a' && c <= 'f') return static_cast<u32>(10 + c - 'a');
    return static_cast<u32>(10 + c - 'A');
}

inline void append_utf8(std::string& out, u32 cp) {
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

inline bool is_continuation(TokKind k) noexcept {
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

inline bool is_reserved_char(char c) noexcept {
    switch (c) {
        case '+': case '*': case '%': case '&': case '|':
        case '^': case '~': case '?': case '$':
            return true;
        default:
            return false;
    }
}

inline u32 col_at(std::string_view src, u32 off) noexcept {
    const size_t pos = std::min<size_t>(off, src.size());
    size_t line_start = 0;
    if (pos > 0) {
        const size_t nl = src.rfind('\n', pos - 1);
        if (nl != std::string_view::npos) {
            line_start = nl + 1;
        } else if (src.size() >= 3 &&
                   static_cast<u8>(src[0]) == 0xEF &&
                   static_cast<u8>(src[1]) == 0xBB &&
                   static_cast<u8>(src[2]) == 0xBF &&
                   pos >= 3) {
            line_start = 3;
        }
    }
    return static_cast<u32>(pos - line_start + 1);
}

struct FastToken {
    TokKind kind = TokKind::Eof;
    bool decoded = false;
    u8 slot = 0;
    u32 offset = 0;
    u32 length = 0;
    u32 line = 1;
    union {
        i64 int_val = 0;
        double float_val;
    };
};

class StreamLexer {
public:
    struct SaveState {
        size_t i = 0;
        u32 line = 1;
        u32 angle_depth = 0;
        bool has_prev = false;
        TokKind prev_kind = TokKind::Eof;
        bool last_was_newline = false;
        bool eof_emitted = false;
        size_t consumed = 0;
        u32 last_end = 0;
        size_t count = 0;
        std::array<FastToken, 4> buf;
        std::array<std::string, 4> decoded;
    };

    StreamLexer(std::string_view src, Diags& diags)
        : src_(src), diags_(diags) {
        if (src_.size() >= 3 &&
            static_cast<u8>(src_[0]) == 0xEF &&
            static_cast<u8>(src_[1]) == 0xBB &&
            static_cast<u8>(src_[2]) == 0xBF) {
            i_ = 3;
        }
    }

    const FastToken& cur() {
        if (count_ == 0) {
            const size_t idx = head_;
            read_next(buf_[idx], decoded_[idx], static_cast<u8>(idx));
            count_ = 1;
        }
        return buf_[head_];
    }

    const FastToken& peek(size_t k) {
        assert(k < buf_.size());
        while (count_ <= k) {
            const size_t idx = (head_ + count_) & 3u;
            read_next(buf_[idx], decoded_[idx], static_cast<u8>(idx));
            ++count_;
        }
        return buf_[(head_ + k) & 3u];
    }

    void advance() {
        const FastToken& t = cur();
        if (t.kind != TokKind::Eof) {
            last_end_ = t.offset + t.length;
            ++consumed_;
            head_ = (head_ + 1u) & 3u;
            --count_;
        }
    }

    size_t consumed() const noexcept { return consumed_; }
    u32 last_end() const noexcept { return last_end_; }
    std::string_view source() const noexcept { return src_; }

    std::string_view raw_text(const FastToken& t) const noexcept {
        if (t.kind == TokKind::Eof) return {};
        if (t.kind == TokKind::Newline) return t.int_val ? ";" : "\n";
        return src_.substr(t.offset, t.length);
    }

    std::string_view str_value(const FastToken& t) const noexcept {
        if (t.decoded) return decoded_[t.slot];
        if (t.kind == TokKind::String || t.kind == TokKind::QIdent) {
            return src_.substr(t.offset + 1, t.length - 2);
        }
        return raw_text(t);
    }

    u32 token_col(const FastToken& t) const noexcept {
        return col_at(src_, t.offset);
    }

    SaveState save() const {
        SaveState s;
        s.i = i_;
        s.line = line_;
        s.angle_depth = angle_depth_;
        s.has_prev = has_prev_;
        s.prev_kind = prev_kind_;
        s.last_was_newline = last_was_newline_;
        s.eof_emitted = eof_emitted_;
        s.consumed = consumed_;
        s.last_end = last_end_;
        s.count = count_;
        for (size_t k = 0; k < count_; ++k) {
            const size_t idx = (head_ + k) & 3u;
            s.buf[k] = buf_[idx];
            s.buf[k].slot = static_cast<u8>(k);
            if (buf_[idx].decoded) s.decoded[k] = decoded_[idx];
        }
        return s;
    }

    void restore(const SaveState& s) {
        i_ = s.i;
        line_ = s.line;
        angle_depth_ = s.angle_depth;
        has_prev_ = s.has_prev;
        prev_kind_ = s.prev_kind;
        last_was_newline_ = s.last_was_newline;
        eof_emitted_ = s.eof_emitted;
        consumed_ = s.consumed;
        last_end_ = s.last_end;
        head_ = 0;
        count_ = s.count;
        for (size_t k = 0; k < count_; ++k) {
            buf_[k] = s.buf[k];
            if (s.buf[k].decoded) decoded_[k] = s.decoded[k];
        }
    }

private:
    char peek_char(size_t k = 0) const noexcept {
        return (i_ + k < src_.size()) ? src_[i_ + k] : '\0';
    }

    bool starts_with(std::string_view p) const noexcept {
        return src_.substr(i_, p.size()) == p;
    }

    bool emit_newline(FastToken& out, bool is_semi) noexcept {
        if (angle_depth_ > 0) return false;
        if (has_prev_ && is_continuation(prev_kind_)) return false;
        if (last_was_newline_) return false;
        last_was_newline_ = true;
        out.kind = TokKind::Newline;
        out.decoded = false;
        out.offset = static_cast<u32>(i_);
        out.length = 1;
        out.line = line_;
        out.int_val = is_semi ? 1 : 0;
        return true;
    }

    void finish_token(FastToken& out, TokKind k, size_t start, u32 sl) noexcept {
        out.kind = k;
        out.offset = static_cast<u32>(start);
        out.length = static_cast<u32>(i_ - start);
        out.line = sl;
        has_prev_ = true;
        prev_kind_ = k;
        last_was_newline_ = false;
    }

    void read_next(FastToken& out, std::string& decoded_str, u8 slot) {
        out.slot = slot;
        const char* data = src_.data();
        const size_t n = src_.size();

        while (i_ < n) {
            char ch = data[i_];
            if (ch == ' ' || ch == '\t') {
                ++i_;
                if (i_ < n && (data[i_] == ' ' || data[i_] == '\t')) {
                    i_ = hal::skip_hspace(data, i_ + 1, n);
                }
                continue;
            }
            if (ch == '\n') {
                ++i_;
                ++line_;
                if (emit_newline(out, false)) return;
                continue;
            }
            if (ch == '\r') {
                ++i_;
                if (i_ < n && data[i_] == '\n') {
                    ++i_;
                    ++line_;
                    if (emit_newline(out, false)) return;
                }
                continue;
            }
            if (ch == ';') {
                ++i_;
                if (emit_newline(out, true)) return;
                continue;
            }
            if (ch == '/' && i_ + 1 < n) {
                char nxt = data[i_ + 1];
                if (nxt == '/') {
                    i_ = hal::skip_line_comment(data, i_ + 2, n);
                    continue;
                }
                if (nxt == '*') {
                    diags_.error("E0005", "block comments are not part of verySL",
                                 line_, col_at(src_, static_cast<u32>(i_)));
                    i_ += 2;
                    while (i_ < n && !(data[i_] == '*' && i_ + 1 < n && data[i_ + 1] == '/')) {
                        if (data[i_] == '\n') ++line_;
                        ++i_;
                    }
                    if (i_ < n) i_ = std::min(i_ + 2, n);
                    continue;
                }
            }
            if (is_ident_start(ch)) {
                const size_t start = i_++;
                i_ = hal::skip_ident_cont(data, i_, n);
                out.decoded = false;
                finish_token(out, TokKind::Ident, start, line_);
                return;
            }
            if (is_digit(ch)) {
                read_number(out);
                return;
            }
            if (ch == '"' || ch == '\'') {
                read_string(out, decoded_str, ch);
                return;
            }
            if (ch == '`') {
                read_qident(out, decoded_str);
                return;
            }
            if (ch == '-' && i_ + 1 < n &&
                (is_digit(data[i_ + 1]) ||
                 (starts_with("-inf") && !is_ident_cont(peek_char(4))))) {
                read_number(out);
                return;
            }
            read_symbol(out);
            return;
        }

        if (!eof_emitted_) {
            eof_emitted_ = true;
            if (angle_depth_ > 0) {
                diags_.error("E0103", "unterminated type argument list `<...>`",
                             line_, col_at(src_, static_cast<u32>(i_)));
            }
        }
        out.kind = TokKind::Eof;
        out.decoded = false;
        out.offset = static_cast<u32>(i_);
        out.length = 0;
        out.line = line_;
    }

    void read_symbol(FastToken& out) {
        const u32 sl = line_;
        const size_t start = i_;
        const char ch = src_[i_];
        const char nxt = peek_char(1);
        out.decoded = false;

        switch (ch) {
            case '{': ++i_; finish_token(out, TokKind::LBrace, start, sl); return;
            case '}': ++i_; finish_token(out, TokKind::RBrace, start, sl); return;
            case '[': ++i_; finish_token(out, TokKind::LBracket, start, sl); return;
            case ']': ++i_; finish_token(out, TokKind::RBracket, start, sl); return;
            case '(': ++i_; finish_token(out, TokKind::LParen, start, sl); return;
            case ')': ++i_; finish_token(out, TokKind::RParen, start, sl); return;
            case ':': ++i_; finish_token(out, TokKind::Colon, start, sl); return;
            case ',': ++i_; finish_token(out, TokKind::Comma, start, sl); return;
            case '/': ++i_; finish_token(out, TokKind::Slash, start, sl); return;
            case '#': ++i_; finish_token(out, TokKind::Hash, start, sl); return;
            case '!': ++i_; finish_token(out, TokKind::Bang, start, sl); return;
            case '=':
                if (nxt == '>') {
                    i_ += 2; finish_token(out, TokKind::FatArrow, start, sl); return;
                }
                if (nxt == '=') {
                    i_ += 2;
                    diags_.error("E0006", "the `==` operator is reserved", sl, col_at(src_, static_cast<u32>(start)));
                    finish_token(out, TokKind::Reserved, start, sl);
                    return;
                }
                ++i_; finish_token(out, TokKind::Equals, start, sl); return;
            case '<':
                if (nxt == '-' && peek_char(2) == '>') {
                    i_ += 3; finish_token(out, TokKind::BiArrow, start, sl); return;
                }
                if (nxt == '-') {
                    i_ += 2; finish_token(out, TokKind::LArrow, start, sl); return;
                }
                if (nxt == '=') {
                    i_ += 2;
                    diags_.error("E0006", "the `<=` operator is reserved in verySL", sl, col_at(src_, static_cast<u32>(start)));
                    finish_token(out, TokKind::Reserved, start, sl);
                    return;
                }
                ++i_;
                ++angle_depth_;
                finish_token(out, TokKind::LAngle, start, sl);
                return;
            case '>':
                ++i_;
                if (angle_depth_ > 0) --angle_depth_;
                finish_token(out, TokKind::RAngle, start, sl);
                return;
            case '-':
                if (nxt == '>') {
                    i_ += 2; finish_token(out, TokKind::RArrow, start, sl); return;
                }
                ++i_;
                diags_.error("E0006", "the `-` operator is reserved", sl, col_at(src_, static_cast<u32>(start)));
                finish_token(out, TokKind::Reserved, start, sl);
                return;
            case '$':
                if (nxt == '{') {
                    i_ += 2; finish_token(out, TokKind::DollarLBrace, start, sl); return;
                }
                ++i_;
                diags_.error("E0006", "the `$` character is reserved; use `${ref}` for eval", sl, col_at(src_, static_cast<u32>(start)));
                finish_token(out, TokKind::Reserved, start, sl);
                return;
            case '.':
                if (nxt == '.') {
                    if (peek_char(2) == '.') {
                        while (i_ < src_.size() && src_[i_] == '.') ++i_;
                        diags_.error("E0115", "`" + std::string(src_.substr(start, i_ - start)) + "` is illegal; use `..P` or `../../P`",
                                     sl, col_at(src_, static_cast<u32>(start)));
                        finish_token(out, TokKind::Error, start, sl);
                        return;
                    }
                    i_ += 2; finish_token(out, TokKind::DotDot, start, sl); return;
                }
                if (is_digit(nxt)) {
                    diags_.error("E0108", "a float cannot start with `.`; write `0.5`", sl, col_at(src_, static_cast<u32>(start)));
                }
                ++i_; finish_token(out, TokKind::Dot, start, sl); return;
            case '@': {
                ++i_;
                if (i_ < src_.size() && (src_[i_] == '"' || src_[i_] == '\'')) {
                    finish_token(out, TokKind::At, start, sl);
                    return;
                }
                auto is_data_ref_ch = [](char c) noexcept {
                    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                           (c >= '0' && c <= '9') || c == '_' || c == '.' ||
                           c == ':' || c == '/' || c == '#' || c == '-';
                };
                while (i_ < src_.size() && is_data_ref_ch(src_[i_])) ++i_;
                finish_token(out, TokKind::At, start, sl);
                return;
            }
            default:
                ++i_;
                if (is_reserved_char(ch)) {
                    diags_.error("E0006", std::string("the `") + ch + "` character is reserved", sl, col_at(src_, static_cast<u32>(start)));
                    finish_token(out, TokKind::Reserved, start, sl);
                } else {
                    diags_.error("E0005", std::string("illegal character `") + ch + "`", sl, col_at(src_, static_cast<u32>(start)));
                    finish_token(out, TokKind::Error, start, sl);
                }
                return;
        }
    }

    void read_number(FastToken& out) {
        const u32 sl = line_;
        const size_t start = i_;
        const char* data = src_.data();
        const size_t n = src_.size();
        out.decoded = false;

        bool neg = false;
        if (data[i_] == '-') {
            neg = true;
            ++i_;
        }
        if (starts_with("inf")) {
            i_ += 3;
            out.float_val = neg ? -std::numeric_limits<double>::infinity()
                                : std::numeric_limits<double>::infinity();
            finish_token(out, TokKind::Float, start, sl);
            return;
        }
        if (i_ + 1 < n && data[i_] == '0' && (data[i_ + 1] == 'x' || data[i_ + 1] == 'X')) {
            i_ += 2;
            const size_t hstart = i_;
            u64 u = 0;
            bool overflow = false;
            while (i_ < n && is_hex(data[i_])) {
                const u32 d = hex_val(data[i_++]);
                if (u > (UINT64_MAX >> 4)) overflow = true;
                else u = (u << 4) | d;
            }
            if (i_ == hstart) {
                diags_.error("E0108", "hex literal needs at least one digit", sl, col_at(src_, static_cast<u32>(start)));
            } else if (overflow) {
                diags_.error("E0108", "hex literal out of 64-bit range", sl, col_at(src_, static_cast<u32>(start)));
                u = UINT64_MAX;
            }
            out.int_val = neg ? static_cast<i64>(0ull - u) : static_cast<i64>(u);
            finish_token(out, TokKind::Int, start, sl);
            return;
        }

        const size_t dstart = i_;
        constexpr u64 kMaxPos = static_cast<u64>(INT64_MAX);
        constexpr u64 kMaxNeg = kMaxPos + 1ull;
        u64 u = 0;
        bool overflow = false;
        while (i_ < n && is_digit(data[i_])) {
            const u32 d = static_cast<u32>(data[i_++] - '0');
            if (u > (kMaxNeg - d) / 10ull) overflow = true;
            else u = u * 10ull + d;
        }
        if (i_ - dstart > 1 && data[dstart] == '0') {
            diags_.error("E0108", "leading zeros are not allowed", sl, col_at(src_, static_cast<u32>(start)));
        }

        bool is_float = false;
        if (i_ + 1 < n && data[i_] == '.' && is_digit(data[i_ + 1])) {
            is_float = true;
            i_ += 2;
            while (i_ < n && is_digit(data[i_])) ++i_;
        }
        if (i_ < n && (data[i_] == 'e' || data[i_] == 'E')) {
            size_t j = i_ + 1;
            if (j < n && (data[j] == '+' || data[j] == '-')) ++j;
            if (j < n && is_digit(data[j])) {
                is_float = true;
                i_ = j + 1;
                while (i_ < n && is_digit(data[i_])) ++i_;
            }
        }

        if (is_float) {
            const size_t len = i_ - dstart;
            double v = 0.0;
            if (len < 128) {
                char buf[128];
                std::copy_n(data + dstart, len, buf);
                buf[len] = '\0';
                v = std::strtod(buf, nullptr);
            } else {
                std::string tmp(data + dstart, len);
                v = std::strtod(tmp.c_str(), nullptr);
            }
            out.float_val = neg ? -v : v;
            finish_token(out, TokKind::Float, start, sl);
            return;
        }

        if (overflow || (!neg && u > kMaxPos) || (neg && u > kMaxNeg)) {
            diags_.error("E0108", "integer literal out of 64-bit signed range", sl, col_at(src_, static_cast<u32>(start)));
            out.int_val = neg ? INT64_MIN : INT64_MAX;
        } else {
            out.int_val = neg ? static_cast<i64>(0ull - u) : static_cast<i64>(u);
        }
        finish_token(out, TokKind::Int, start, sl);
    }

    void read_qident(FastToken& out, std::string& decoded_str) {
        const u32 sl = line_;
        const size_t start = i_++;
        const char* data = src_.data();
        const size_t n = src_.size();

        i_ = hal::skip_qident_plain(data, i_, n);
        if (i_ < n && data[i_] == '`' && (i_ + 1 >= n || data[i_ + 1] != '`')) {
            ++i_;
            if (i_ - start == 2) {
                diags_.error("E0107", "empty quoted identifier", sl, col_at(src_, static_cast<u32>(start)));
            }
            out.decoded = false;
            finish_token(out, TokKind::QIdent, start, sl);
            return;
        }

        decoded_str.assign(data + start + 1, i_ - (start + 1));
        bool closed = false;
        while (i_ < n) {
            char c = data[i_];
            if (c == '\n') break;
            if (c == '`') {
                if (i_ + 1 < n && data[i_ + 1] == '`') {
                    i_ += 2;
                    decoded_str.push_back('`');
                    continue;
                }
                ++i_;
                closed = true;
                break;
            }
            decoded_str.push_back(data[i_++]);
        }
        if (!closed) diags_.error("E0107", "unterminated quoted identifier", sl, col_at(src_, static_cast<u32>(start)));
        if (decoded_str.empty()) diags_.error("E0107", "empty quoted identifier", sl, col_at(src_, static_cast<u32>(start)));
        out.decoded = true;
        finish_token(out, TokKind::QIdent, start, sl);
    }

    void read_string(FastToken& out, std::string& decoded_str, char quote) {
        const u32 sl = line_;
        const size_t start = i_;
        const char* data = src_.data();
        const size_t n = src_.size();

        if (i_ + 2 < n && data[i_ + 1] == quote && data[i_ + 2] == quote) {
            size_t run = 3;
            while (i_ + run < n && data[i_ + run] == quote) ++run;
            read_fence(out, decoded_str, quote, run, start, sl);
            return;
        }

        i_ = hal::skip_string_plain(data, i_ + 1, n, quote);
        if (i_ < n && data[i_] == quote) {
            ++i_;
            out.decoded = false;
            finish_token(out, TokKind::String, start, sl);
            return;
        }

        decoded_str.assign(data + start + 1, i_ - (start + 1));
        bool closed = false;
        while (i_ < n) {
            char c = data[i_];
            if (c == '\n') break;
            if (c == '\\') {
                ++i_;
                char esc = (i_ < n) ? data[i_++] : '\0';
                if (esc == '\n') ++line_;
                switch (esc) {
                    case '\\': decoded_str.push_back('\\'); break;
                    case '"': decoded_str.push_back('"'); break;
                    case '\'': decoded_str.push_back('\''); break;
                    case 'n': decoded_str.push_back('\n'); break;
                    case 'r': decoded_str.push_back('\r'); break;
                    case 't': decoded_str.push_back('\t'); break;
                    case 'x':
                    case 'u':
                    case 'U': {
                        const size_t need = (esc == 'x') ? 2 : (esc == 'u' ? 4 : 8);
                        u32 cp = 0;
                        bool ok = true;
                        for (size_t k = 0; k < need; ++k) {
                            if (i_ >= n || !is_hex(data[i_])) {
                                ok = false;
                                break;
                            }
                            cp = (cp << 4) | hex_val(data[i_++]);
                        }
                        if (!ok || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) {
                            diags_.error("E0002", std::string("invalid `\\") + esc + "` unicode/hex escape",
                                         line_, col_at(src_, static_cast<u32>(i_)));
                        } else {
                            append_utf8(decoded_str, cp);
                        }
                        break;
                    }
                    default:
                        diags_.error("E0002", std::string("unknown escape `\\") + esc + "`",
                                     line_, col_at(src_, static_cast<u32>(i_)));
                        decoded_str.push_back(esc);
                        break;
                }
                continue;
            }
            if (c == quote) {
                ++i_;
                closed = true;
                break;
            }
            decoded_str.push_back(data[i_++]);
        }
        if (!closed) diags_.error("E0003", "unterminated string literal", sl, col_at(src_, static_cast<u32>(start)));
        out.decoded = true;
        finish_token(out, TokKind::String, start, sl);
    }

    void read_fence(FastToken& out, std::string& decoded_str, char quote, size_t run, size_t start, u32 sl) {
        const char* data = src_.data();
        const size_t n = src_.size();
        i_ += run;
        while (i_ < n && data[i_] != '\r' && data[i_] != '\n') ++i_;
        if (i_ < n && data[i_] == '\r') ++i_;
        if (i_ >= n || data[i_] != '\n') {
            diags_.error("E0004", "fenced string must start with a newline after opening fence",
                         sl, col_at(src_, static_cast<u32>(start)));
            decoded_str.clear();
            out.decoded = true;
            finish_token(out, TokKind::String, start, sl);
            return;
        }
        ++i_;
        ++line_;
        std::vector<std::string> lines;
        bool closed = false;
        std::string margin;
        std::string fence(run, quote);
        while (i_ < n) {
            std::string ln;
            while (i_ < n && data[i_] != '\n') {
                char c = data[i_++];
                if (c != '\r') ln.push_back(c);
            }
            const size_t first = ln.find_first_not_of(" \t");
            std::string lead = (first == std::string::npos) ? ln : ln.substr(0, first);
            std::string stripped = (first == std::string::npos) ? "" : ln.substr(first);
            if (stripped.rfind(fence, 0) == 0) {
                std::string rest = stripped.substr(run);
                if (rest.find_first_not_of(" \t") == std::string::npos) {
                    closed = true;
                    margin = std::move(lead);
                    break;
                }
            }
            lines.push_back(std::move(ln));
            if (i_ < n && data[i_] == '\n') {
                ++i_;
                ++line_;
            }
        }
        if (!closed) {
            diags_.error("E0003", "unterminated fenced string", sl, col_at(src_, static_cast<u32>(start)));
        }
        decoded_str.clear();
        for (size_t idx = 0; idx < lines.size(); ++idx) {
            if (idx > 0) decoded_str.push_back('\n');
            const auto& ln = lines[idx];
            if (ln.find_first_not_of(" \t") == std::string::npos) continue;
            if (!margin.empty() && ln.rfind(margin, 0) == 0) {
                decoded_str.append(ln, margin.size(), std::string::npos);
            } else if (!margin.empty()) {
                diags_.error("E0004", "fenced string line does not start with closing margin",
                             sl, col_at(src_, static_cast<u32>(start)));
                decoded_str += ln;
            } else {
                decoded_str += ln;
            }
        }
        out.decoded = true;
        finish_token(out, TokKind::String, start, sl);
    }

    std::string_view src_;
    Diags& diags_;
    size_t i_ = 0;
    u32 line_ = 1;
    u32 angle_depth_ = 0;
    bool has_prev_ = false;
    TokKind prev_kind_ = TokKind::Eof;
    bool last_was_newline_ = false;
    bool eof_emitted_ = false;
    size_t consumed_ = 0;
    u32 last_end_ = 0;
    std::array<FastToken, 4> buf_;
    std::array<std::string, 4> decoded_;
    size_t head_ = 0;
    size_t count_ = 0;
};

}  // namespace vsl::text::detail
