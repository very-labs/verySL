#pragma once

#include "vsl/text/diag.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace vsl::text {

enum class TokKind : u8 {
    Ident,
    QIdent,
    Int,
    Float,
    String,
    LBrace,
    RBrace,
    LBracket,
    RBracket,
    LParen,
    RParen,
    LAngle,
    RAngle,
    Colon,
    Comma,
    Dot,
    DotDot,
    Slash,
    Hash,
    At,
    Bang,
    DollarLBrace,   // `${`
    Equals,
    LArrow,
    RArrow,
    BiArrow,
    FatArrow,
    Newline,
    Eof,
    Reserved,
    Error,
};

struct Token {
    TokKind kind = TokKind::Eof;
    std::string text;       // raw lexeme
    std::string str_val;    // decoded value for QIdent / String
    i64 int_val = 0;
    double float_val = 0.0;
    u32 line = 1;
    u32 col = 1;
    u32 offset = 0;
    u32 length = 0;
};

struct CommentTrivia {
    u32 line = 1;
    u32 col = 1;
    u32 offset = 0;
    u32 length = 0;
    bool standalone = true;  // true if only whitespace preceded `//` on this line
    std::string text;        // full `//...` text without trailing newline
};

struct LineSnapshot {
    u32 line = 1;
    u32 offset = 0;
    u32 angle_depth = 0;
    bool has_prev = false;
    TokKind prev_kind = TokKind::Eof;
    size_t token_index = 0;
    size_t comment_index = 0;
};

struct LexResult {
    std::vector<Token> tokens;
    std::vector<CommentTrivia> comments;
    std::vector<LineSnapshot> line_snapshots;
    Diags diags;
};

LexResult tokenize(std::string_view src);

/// Incremental line-level rescan: reuses tokens/comments before `changed_line` (1-based)
/// using the line-start lexer snapshot, and rescans from `changed_line` onward.
LexResult rescan_from_line(const LexResult& prev, std::string_view new_src, u32 changed_line);

/// Move-reuse variant: unchanged prefix tokens/comments are moved, not copied.
LexResult rescan_from_line(LexResult&& prev, std::string_view new_src, u32 changed_line);

}  // namespace vsl::text
