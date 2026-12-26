#!/usr/bin/env python3
"""verySL reference prototype (NON-NORMATIVE).

One Entry, one Container, one Mount. Validates docs/spec.md:
  * unified addressing (/, ./, ../, ., .., #N; no ...P);
  * any Entry (including anonymous flow nodes, bare `<-`, inline EntryValue,
    and package/using frames) may carry prefix decorators;
  * `#[...]` groups ordered metadata; `#[!ref]` points to a `!ref = [...]` declaration;
  * canonical printing reaches a fixed point;
  * lossless projection to / from VSLB (vslb.py) and Merkle diff (vsldiff.py).

Usage:
    python3 prototype/vsl.py check FILE...
    python3 prototype/vsl.py ast   FILE
    python3 prototype/vsl.py fmt   FILE [--write]
    python3 prototype/vsl.py hash  FILE
    python3 prototype/vsl.py diff  OLD_FILE NEW_FILE
"""

from __future__ import annotations

import json
import re
import sys
from dataclasses import dataclass, field, asdict
from typing import Any, Optional, Union

# ---------------------------------------------------------------------------
# Diagnostics
# ---------------------------------------------------------------------------


@dataclass
class Diag:
    code: str
    message: str
    line: int
    col: int
    severity: str = "error"

    def __str__(self) -> str:
        return f"{self.severity} {self.code} {self.line}:{self.col}: {self.message}"


class Diags:
    def __init__(self) -> None:
        self.items: list[Diag] = []

    def add(self, code: str, message: str, line: int = 1, col: int = 1,
            severity: str = "error") -> None:
        self.items.append(Diag(code, message, line, col, severity))

    def errors(self) -> list[Diag]:
        return [d for d in self.items if d.severity == "error"]

    def __bool__(self) -> bool:
        return bool(self.items)


# ---------------------------------------------------------------------------
# Tokens
# ---------------------------------------------------------------------------

K = dict(
    IDENT="IDENT", QIDENT="QIDENT", INT="INT", FLOAT="FLOAT", STRING="STRING",
    LBRACE="LBRACE", RBRACE="RBRACE", LBRACKET="LBRACKET", RBRACKET="RBRACKET",
    LPAREN="LPAREN", RPAREN="RPAREN", LANGLE="LANGLE", RANGLE="RANGLE",
    COLON="COLON", COMMA="COMMA", DOT="DOT", DOTDOT="DOTDOT", SLASH="SLASH",
    HASH="HASH", MOUNT="MOUNT", AT="AT", EVAL_OPEN="EVAL_OPEN", BANG="BANG", EQUALS="EQUALS", LARROW="LARROW",
    RARROW="RARROW", BIARROW="BIARROW", FATARROW="FATARROW",
    NEWLINE="NEWLINE", EOF="EOF", RESERVED="RESERVED", ERROR="ERROR",
)

CONTINUATION = {
    K["COLON"], K["EQUALS"], K["LARROW"], K["RARROW"], K["BIARROW"],
    K["FATARROW"], K["COMMA"], K["MOUNT"], K["DOT"], K["DOTDOT"], K["SLASH"],
}

RESERVED_CHARS = set("+*%&|^~?$")

IDENT_RE = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")
BARE_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")


def is_digit(ch: str) -> bool:
    return "0" <= ch <= "9"


def is_alpha(ch: str) -> bool:
    return ("a" <= ch <= "z") or ("A" <= ch <= "Z")


@dataclass
class Tok:
    kind: str
    text: str
    line: int
    col: int
    offset: int
    end: int
    value: Any = None

    def __repr__(self) -> str:
        return f"Tok({self.kind},{self.text!r})"


# ---------------------------------------------------------------------------
# Tokenizer
# ---------------------------------------------------------------------------


class Tokenizer:
    def __init__(self, src: str, filename: str = "<input>") -> None:
        self.src = src
        self.n = len(src)
        self.i = 0
        self.line = 1
        self.col = 1
        self.filename = filename
        self.toks: list[Tok] = []
        self.diags = Diags()
        self.angle_depth = 0
        self.prev_kind: Optional[str] = None

    def peek(self, k: int = 0) -> str:
        j = self.i + k
        return self.src[j] if j < self.n else ""

    def adv(self, count: int = 1) -> str:
        out = ""
        for _ in range(count):
            if self.i >= self.n:
                break
            ch = self.src[self.i]
            out += ch
            self.i += 1
            if ch == "\n":
                self.line += 1
                self.col = 1
            else:
                self.col += 1
        return out

    def add(self, kind: str, text: str, value: Any = None) -> None:
        self.toks.append(Tok(kind, text, self.line, self.col, self.i - len(text),
                             self.i, value))
        if kind != K["NEWLINE"]:
            self.prev_kind = kind

    def add_newline(self, text: str = "\n") -> None:
        if self.angle_depth > 0:
            return
        if self.prev_kind in CONTINUATION:
            return
        if self.toks and self.toks[-1].kind == K["NEWLINE"]:
            return
        self.add(K["NEWLINE"], text, None)

    def error(self, code: str, message: str, line: int = None, col: int = None) -> None:
        self.diags.add(code, message, line or self.line, col or self.col)

    def run(self) -> tuple[list[Tok], Diags]:
        src = self.src
        if src.startswith("\ufeff"):
            self.i = 1
        while self.i < self.n:
            ch = self.peek()
            if ch in " \t":
                self.adv()
                continue
            if ch == "\r":
                self.adv()
                if self.peek() == "\n":
                    self.adv()
                    self.add_newline("\n")
                continue
            if ch == "\n":
                self.adv()
                self.add_newline("\n")
                continue
            if ch == ";":
                self.adv()
                self.add_newline(";")
                continue
            if ch == "/" and self.peek(1) == "/":
                while self.i < self.n and self.peek() != "\n":
                    self.adv()
                continue
            if ch == "/" and self.peek(1) == "*":
                self.error("E0005", "block comments are not part of verySL")
                self.adv(2)
                while self.i < self.n and not (self.peek() == "*" and self.peek(1) == "/"):
                    self.adv()
                self.adv(2)
                continue
            if ch == "`":
                self.read_qident()
                continue
            if ch == '"' or ch == "'":
                self.read_string(ch)
                continue
            if is_digit(ch):
                self.read_number()
                continue
            if ch == "-" and (is_digit(self.peek(1)) or src.startswith("-inf", self.i)):
                self.read_number()
                continue
            if is_alpha(ch) or ch == "_":
                m = IDENT_RE.match(src, self.i)
                text = m.group(0)
                self.adv(len(text))
                self.add(K["IDENT"], text, text)
                continue
            self.read_symbol()
        if self.angle_depth > 0:
            self.error("E0103", "unterminated type argument list `<...>`")
        self.toks.append(Tok(K["EOF"], "", self.line, self.col, self.i, self.i))
        return self.toks, self.diags

    def read_symbol(self) -> None:
        ch = self.peek()
        nxt = self.peek(1)

        if ch == "<":
            if nxt == "-" and self.peek(2) == ">":
                self.adv(3); self.add(K["BIARROW"], "<->"); return
            if nxt == "-":
                self.adv(2); self.add(K["LARROW"], "<-"); return
            if nxt == "=":
                self.adv(2)
                self.error("E0006", "the `<=` operator is reserved in verySL")
                self.add(K["RESERVED"], "<="); return
            self.adv(); self.angle_depth += 1; self.add(K["LANGLE"], "<"); return
        if ch == ">":
            self.adv()
            if self.angle_depth > 0:
                self.angle_depth -= 1
            self.add(K["RANGLE"], ">"); return
        if ch == "=":
            if nxt == ">":
                self.adv(2); self.add(K["FATARROW"], "=>"); return
            if nxt == "=":
                self.adv(2)
                self.error("E0006", "the `==` operator is reserved; verySL has no expressions")
                self.add(K["RESERVED"], "=="); return
            self.adv(); self.add(K["EQUALS"], "="); return
        if ch == "-":
            if nxt == ">":
                self.adv(2); self.add(K["RARROW"], "->"); return
            self.adv()
            self.error("E0006", "the `-` operator is reserved; write an application instead")
            self.add(K["RESERVED"], "-"); return
        if ch == "+":
            self.adv()
            self.error("E0006", "the `+` operator is reserved; write an application (`Add { A <- x, B <- y }`)")
            self.add(K["RESERVED"], "+"); return
        if ch == "$" and nxt == "{":
            self.adv(2); self.add(K["EVAL_OPEN"], "${"); return
        if ch in RESERVED_CHARS:
            self.adv(); self.error("E0006", f"the `{ch}` character is reserved in verySL")
            self.add(K["RESERVED"], ch); return
        if ch == "{":
            self.adv(); self.add(K["LBRACE"], "{"); return
        if ch == "}":
            self.adv(); self.add(K["RBRACE"], "}"); return
        if ch == "[":
            self.adv(); self.add(K["LBRACKET"], "["); return
        if ch == "]":
            self.adv(); self.add(K["RBRACKET"], "]"); return
        if ch == "(":
            self.adv(); self.add(K["LPAREN"], "("); return
        if ch == ")":
            self.adv(); self.add(K["RPAREN"], ")"); return
        if ch == ":":
            self.adv(); self.add(K["COLON"], ":"); return
        if ch == ",":
            self.adv(); self.add(K["COMMA"], ","); return
        if ch == ".":
            if nxt == ".":
                if self.peek(2) == ".":
                    dots = ""
                    while self.peek() == ".":
                        dots += self.adv()
                    self.error("E0115", f"`{dots}` is illegal; use `..P` for outer lookup or `../../P` for exact parent path")
                    self.add(K["ERROR"], dots); return
                self.adv(2); self.add(K["DOTDOT"], ".."); return
            if is_digit(nxt):
                self.error("E0108", "a float cannot start with `.`; write `0.5`")
            self.adv(); self.add(K["DOT"], "."); return
        if ch == "/":
            self.adv(); self.add(K["SLASH"], "/"); return
        if ch == "#":
            self.adv(); self.add(K["MOUNT"] if nxt == "[" else K["HASH"], "#"); return
        if ch == "@":
            start = self.i
            self.adv()
            if self.peek() in ('"', "'"):
                self.add(K["AT"], "@", "")
                return
            chars: list[str] = []
            while self.peek() and (self.peek().isalnum() or self.peek() in "_.:/#-"):
                chars.append(self.adv())
            self.add(K["AT"], self.src[start:self.i], "".join(chars))
            return
        if ch == "!":
            self.adv(); self.add(K["BANG"], "!"); return
        self.error("E0005", f"illegal character {ch!r}")
        self.adv(); self.add(K["ERROR"], ch)

    def read_number(self) -> None:
        start = self.i
        start_line, start_col = self.line, self.col
        neg = False
        if self.peek() == "-":
            neg = True
            self.adv()
        if self.src.startswith("inf", self.i):
            self.adv(3)
            self.add(K["FLOAT"], self.src[start:self.i], float("-inf") if neg else float("inf"))
            return
        if self.peek() == "0" and self.peek(1) and self.peek(1) in "xX":
            self.adv(2)
            h = ""
            while self.peek() and (is_digit(self.peek()) or self.peek().lower() in "abcdef"):
                h += self.adv()
            if not h:
                self.error("E0108", "hex literal needs at least one digit", start_line, start_col)
            self.add(K["INT"], self.src[start:self.i], -int(h, 16) if neg else int(h, 16))
            return
        digits = ""
        while is_digit(self.peek()):
            digits += self.adv()
        if len(digits) > 1 and digits[0] == "0":
            self.error("E0108", "leading zeros are not allowed", start_line, start_col)
        is_float = False
        if self.peek() == "." and is_digit(self.peek(1)):
            is_float = True
            self.adv()
            digits += "."
            while is_digit(self.peek()):
                digits += self.adv()
        if self.peek() in "eE":
            j = 1
            if self.peek(j) in "+-":
                j += 1
            if is_digit(self.peek(j)):
                is_float = True
                digits += self.adv()
                if self.peek() in "+-":
                    digits += self.adv()
                while is_digit(self.peek()):
                    digits += self.adv()
        text = self.src[start:self.i]
        if is_float:
            self.add(K["FLOAT"], text, -float(digits) if neg else float(digits))
        else:
            self.add(K["INT"], text, -int(digits) if neg else int(digits))

    def read_qident(self) -> None:
        start_line, start_col = self.line, self.col
        start = self.i
        self.adv()
        out = ""
        closed = False
        while self.i < self.n:
            ch = self.peek()
            if ch == "\n":
                break
            if ch == "`":
                if self.peek(1) == "`":
                    self.adv(2); out += "`"; continue
                self.adv(); closed = True; break
            out += self.adv()
        if not closed:
            self.error("E0107", "unterminated quoted identifier", start_line, start_col)
        if out == "":
            self.error("E0107", "empty quoted identifier", start_line, start_col)
        self.add(K["QIDENT"], self.src[start:self.i], out)

    def read_string(self, quote: str) -> None:
        start_line, start_col = self.line, self.col
        start = self.i
        run = 0
        while self.peek(run) == quote:
            run += 1
        if run >= 3:
            self.read_fence(quote, run, start, start_line, start_col)
            return
        self.adv()
        out = ""
        closed = False
        while self.i < self.n:
            ch = self.peek()
            if ch == "\n":
                break
            if ch == "\\":
                self.adv()
                esc = self.adv()
                mapping = {"\\": "\\", '"': '"', "'": "'", "n": "\n", "r": "\r", "t": "\t"}
                if esc in mapping:
                    out += mapping[esc]
                elif esc in ("x", "u", "U"):
                    width = 2 if esc == "x" else (4 if esc == "u" else 8)
                    digits = self.src[self.i:self.i + width]
                    if len(digits) == width and all(c in "0123456789abcdefABCDEF" for c in digits):
                        for _ in range(width):
                            self.adv()
                        cp = int(digits, 16)
                        if cp <= 0x10FFFF and not (0xD800 <= cp <= 0xDFFF):
                            out += chr(cp)
                        else:
                            self.error("E0002", f"invalid unicode escape `\\{esc}{digits}`", self.line, self.col)
                    else:
                        self.error("E0002", f"invalid hex escape `\\{esc}`", self.line, self.col)
                else:
                    self.error("E0002", f"unknown escape `\\{esc}`", self.line, self.col)
                    out += esc
                continue
            if ch == quote:
                self.adv(); closed = True; break
            out += self.adv()
        if not closed:
            self.error("E0003", "unterminated string literal", start_line, start_col)
        self.add(K["STRING"], self.src[start:self.i], out)

    def read_fence(self, quote: str, run: int, start: int,
                   start_line: int, start_col: int) -> None:
        self.adv(run)
        while self.i < self.n and self.peek() not in "\r\n":
            self.adv()
        if self.peek() == "\r":
            self.adv()
        if self.peek() != "\n":
            self.error("E0004", "a fenced string must start with a newline after the fence",
                       start_line, start_col)
            self.add(K["STRING"], self.src[start:self.i], "")
            return
        self.adv()
        lines: list[str] = []
        closing = None
        margin = ""
        while self.i < self.n:
            line_text = ""
            while self.i < self.n and self.peek() != "\n":
                line_text += self.adv()
            stripped = line_text.lstrip(" \t")
            lead = line_text[:len(line_text) - len(stripped)]
            if stripped.startswith(quote * run):
                rest = stripped[run:]
                if rest.strip() == "":
                    closing = line_text
                    margin = lead
                    break
            lines.append(line_text)
            if self.peek() == "\n":
                self.adv()
        if closing is None:
            self.error("E0003", "unterminated fenced string", start_line, start_col)
        contents = []
        for ln in lines:
            if ln.strip() == "":
                contents.append("")
            elif margin and ln.startswith(margin):
                contents.append(ln[len(margin):])
            elif margin:
                self.error("E0004", "fenced string line does not start with the closing fence margin",
                           start_line, start_col)
                contents.append(ln)
            else:
                contents.append(ln)
        self.add(K["STRING"], self.src[start:self.i], "\n".join(contents))


# ---------------------------------------------------------------------------
# L0 Core Model
# ---------------------------------------------------------------------------


@dataclass
class Part:
    sep: Optional[str]
    name: str               # "" for anonymous `#N` segment
    quoted: bool = False
    ordinal: Optional[int] = None


@dataclass
class Ref:
    # scope: None | "/" | "./" | "../" | "." | ".."
    scope: Optional[str]
    parts: list[Part] = field(default_factory=list)
    up_levels: int = 0      # >= 1 when scope == "../"


@dataclass
class Scalar:
    kind: str               # int | float | string | nan | inf | neginf
    value: Any = None


@dataclass
class Container:
    kind: str               # brace | bracket | paren
    role: str               # block | object | list | params | bag
    entries: list["Entry"] = field(default_factory=list)


@dataclass
class Mount:
    path: Optional[Ref]     # None for an anonymous bag
    ref: bool = False       # True for `#[!ref]`
    payload: Any = None     # Container | Value | None


@dataclass
class Entry:
    head: Optional[Ref] = None
    typeargs: list["Type"] = field(default_factory=list)
    params: Optional[Container] = None
    tail: Optional["Tail"] = None
    mounts: list[Mount] = field(default_factory=list)


@dataclass
class EntryValue:
    entry: Entry


@dataclass
class Tail:
    kind: str               # typed | bind | in | out | inout | body | bare
    type: Optional["Type"] = None
    init: Optional["Tail"] = None
    value: Any = None
    targets: Optional[list[Ref]] = None
    block: Optional[Container] = None


# Types ---------------------------------------------------------------------

@dataclass
class TNamed:
    ref: Ref


@dataclass
class TSeq:
    elem: "Type"
    length: Optional[int] = None


@dataclass
class TApply:
    base: "Type"
    args: list["Type"] = field(default_factory=list)


@dataclass
class TColumns:
    elem: "Type"
    names: list[str] = field(default_factory=list)


@dataclass
class TFunc:
    params: list["Type"] = field(default_factory=list)
    ret: Optional["Type"] = None


Type = Union[TNamed, TSeq, TApply, TColumns, TFunc]
Value = Union[Scalar, Ref, Container, EntryValue]


@dataclass
class Document:
    package: Optional[Ref] = None
    usings: list[Ref] = field(default_factory=list)
    entries: list[Entry] = field(default_factory=list)
    package_mounts: list[Mount] = field(default_factory=list)
    using_mounts: list[list[Mount]] = field(default_factory=list)
    metadata_decls: list[Entry] = field(default_factory=list)

    def expanded_mounts(self, mounts: list[Mount]) -> list[Mount]:
        declarations = {}
        for decl in self.metadata_decls:
            name = print_metadata_ref(decl.head)
            if name in declarations:
                raise ValueError(f"duplicate metadata declaration !{name}")
            declarations[name] = decl.mounts
        result = []
        active = set()
        stack = [(None, iter(mounts))]
        steps = 0
        while stack:
            name, items = stack[-1]
            item = next(items, None)
            if item is None:
                stack.pop()
                active.discard(name)
                continue
            steps += 1
            if steps > 1_000_000:
                raise ValueError("metadata expansion limit exceeded")
            if not item.ref or item.path.scope == "/":
                result.append(item)
                continue
            target = print_metadata_ref(item.path)
            if target not in declarations:
                raise ValueError(f"unresolved metadata reference !{target}")
            if target in active:
                raise ValueError(f"metadata cycle at !{target}")
            active.add(target)
            stack.append((target, iter(declarations[target])))
        return result


# ---------------------------------------------------------------------------
# Parser
# ---------------------------------------------------------------------------


class ParseError(Exception):
    def __init__(self, code: str, message: str, tok: Tok) -> None:
        super().__init__(message)
        self.code = code
        self.message = message
        self.tok = tok


def member_name(entry: Entry) -> str:
    head = entry.head
    if not head or not head.parts or (len(head.parts) == 1 and head.parts[0].ordinal is not None):
        raise ValueError("expected a named member")
    return print_ref(head)


def address_segments(entries: list[Entry], positional: bool) -> list[str]:
    if positional:
        return [f"#{i}" for i in range(len(entries))]
    names = [member_name(entry) for entry in entries]
    if len(set(names)) != len(names):
        raise ValueError("duplicate member")
    return names


REF_START = {K["IDENT"], K["QIDENT"], K["SLASH"], K["DOT"], K["DOTDOT"], K["HASH"]}
TAIL_START = {K["COLON"], K["EQUALS"], K["LARROW"], K["RARROW"], K["BIARROW"],
              K["FATARROW"], K["LBRACE"], K["LBRACKET"]}
STOP = {K["COMMA"], K["NEWLINE"], K["RBRACE"], K["RBRACKET"], K["RPAREN"],
        K["EOF"]}


class Parser:
    def __init__(self, toks: list[Tok], diags: Diags) -> None:
        self.toks = toks
        self.diags = diags
        self.pos = 0
        self.in_meta_depth = 0

    # -- helpers -----------------------------------------------------------
    def cur(self) -> Tok:
        return self.toks[min(self.pos, len(self.toks) - 1)]

    def peek(self, k: int = 1) -> Tok:
        return self.toks[min(self.pos + k, len(self.toks) - 1)]

    def at(self, kind: str) -> bool:
        return self.cur().kind == kind

    def match(self, kind: str) -> bool:
        if self.at(kind):
            self.pos += 1
            return True
        return False

    def expect(self, kind: str, what: str) -> Tok:
        if not self.at(kind):
            t = self.cur()
            raise ParseError("E0101", f"expected {what}, found {t.kind} {t.text!r}", t)
        t = self.cur()
        self.pos += 1
        return t

    def skip_seps(self) -> None:
        while self.at(K["NEWLINE"]) or self.at(K["COMMA"]):
            self.pos += 1

    def recover(self) -> None:
        while True:
            t = self.cur()
            if t.kind in (K["NEWLINE"], K["COMMA"], K["RBRACE"], K["RBRACKET"],
                          K["RPAREN"], K["EOF"]):
                if t.kind in (K["NEWLINE"], K["COMMA"]):
                    self.pos += 1
                return
            self.pos += 1

    # -- document ----------------------------------------------------------
    def parse_document(self) -> Document:
        doc = Document()
        names: set[str] = set()
        self.skip_seps()
        while True:
            saved = self.pos
            saved_diags = len(self.diags.items)
            if not self.try_frame(doc):
                self.pos = saved
                del self.diags.items[saved_diags:]
                break
            self.skip_seps()
        while not self.at(K["EOF"]):
            if self.cur().kind in (K["RBRACE"], K["RBRACKET"], K["RPAREN"]):
                t = self.cur()
                self.diags.add("E0102", f"unexpected `{t.text}` at top level", t.line, t.col)
                self.pos += 1
                self.skip_seps()
                continue
            before = self.pos
            try:
                if self.match(K["BANG"]):
                    head = self.parse_metadata_ref(declaration=True)
                    self.expect(K["EQUALS"], "`=`")
                    mounts = self.parse_metadata_list()
                    self.end_entry()
                    doc.metadata_decls.append(Entry(head=head, mounts=mounts))
                else:
                    entry = self.parse_entry()
                    if entry is not None:
                        self.check_member(entry, names, self.toks[before])
                        doc.entries.append(entry)
            except ParseError as e:
                self.diags.add(e.code, e.message, e.tok.line, e.tok.col)
                self.recover()
            self.skip_seps()
            if self.pos == before and not self.at(K["EOF"]):
                self.pos += 1
        return doc

    def try_frame(self, doc: Document) -> bool:
        saved = self.pos
        saved_diags = len(self.diags.items)
        try:
            prefix: list[Mount] = []
            if self.at(K["MOUNT"]):
                prefix = self.parse_prefix_decorators()
            if not self.at(K["IDENT"]):
                self.pos = saved
                del self.diags.items[saved_diags:]
                return False
            word = self.cur().text
            if word not in ("package", "using"):
                self.pos = saved
                del self.diags.items[saved_diags:]
                return False
            self.pos += 1
            ref = self.parse_ref()
            mounts = prefix
            if self.at(K["MOUNT"]):
                try:
                    while self.at(K["MOUNT"]):
                        t = self.cur()
                        self.pos += 1
                        items = self.parse_metadata_list()
                        if any(not m.ref for m in items):
                            self.diags.add("E0135", "trailing metadata must contain only `!ref` references",
                                           t.line, t.col)
                        else:
                            mounts.extend(items)
                except ParseError as err:
                    self.diags.add(err.code, err.message, err.tok.line, err.tok.col)
                    while not self.at(K["NEWLINE"]) and not self.at(K["EOF"]):
                        self.pos += 1
            if not self.at(K["NEWLINE"]) and not self.at(K["EOF"]):
                self.pos = saved
                del self.diags.items[saved_diags:]
                return False
            if ref.scope != "/":
                self.diags.add("E0205", f"`{word}` path must be absolute",
                               self.cur().line, self.cur().col)
            if any(p.ordinal is not None for p in ref.parts):
                self.diags.add("E0205", "package paths may not contain list indices",
                               self.cur().line, self.cur().col)
            if word == "package":
                if doc.package is not None:
                    self.diags.add("E0202", "duplicate `package`",
                                   self.cur().line, self.cur().col)
                doc.package = ref
                doc.package_mounts = mounts
            else:
                doc.usings.append(ref)
                doc.using_mounts.append(mounts)
            self.match(K["NEWLINE"])
            return True
        except ParseError:
            self.pos = saved
            del self.diags.items[saved_diags:]
            return False

    def parse_metadata_ref(self, declaration: bool = False) -> Ref:
        t = self.cur()
        if t.kind == K["INT"] and re.fullmatch(r"0|[1-9][0-9]*", t.text):
            self.pos += 1
            return Ref(None, [Part(None, str(t.value))])
        if t.kind not in (K["IDENT"], K["QIDENT"]) and (declaration or not self.at(K["SLASH"])):
            raise ParseError("E0132", "expected a metadata name or number", t)
        ref = self.parse_ref()
        if (ref.scope is None and len(ref.parts) != 1) or any(p.ordinal is not None for p in ref.parts):
            raise ParseError("E0132", "invalid metadata name", t)
        return ref

    def parse_decorator(self) -> list[Mount]:
        at_tok = self.expect(K["MOUNT"], "`#`")
        if self.in_meta_depth > 0:
            self.diags.add("E0130", "decorators are not allowed inside an annotation payload",
                           at_tok.line, at_tok.col)
        return self.parse_metadata_list()

    def parse_metadata_list(self) -> list[Mount]:
        self.expect(K["LBRACKET"], "`[`")
        while self.match(K["NEWLINE"]):
            pass
        if self.at(K["RBRACKET"]):
            raise ParseError("E0132", "metadata list cannot be empty", self.cur())
        items = []
        while not self.at(K["RBRACKET"]):
            items.append(self.parse_metadata_item())
            if self.at(K["RBRACKET"]):
                break
            if not self.match(K["COMMA"]) and not self.match(K["NEWLINE"]):
                raise ParseError("E0132", "expected a comma or newline between metadata items", self.cur())
            while self.match(K["NEWLINE"]):
                pass
        self.pos += 1
        return items

    def parse_metadata_item(self) -> Mount:
        if self.at(K["MOUNT"]):
            raise ParseError("E0130", "nested annotations are not allowed", self.cur())
        if self.match(K["BANG"]):
            ref = self.parse_metadata_ref()
            if self.cur().kind in (K["LBRACE"], K["LBRACKET"], K["LPAREN"], K["EQUALS"]):
                raise ParseError("E0131", "metadata references cannot carry a payload", self.cur())
            return Mount(path=ref, ref=True, payload=None)

        if self.at(K["LBRACE"]):
            payload = self.parse_container("brace", "bag", enter_meta=True)
            return Mount(path=None, ref=False, payload=payload)

        if not self.starts_ref():
            raise ParseError("E0132", "expected a metadata item", self.cur())

        path = self.parse_ref()
        payload: Any = None
        if self.at(K["LBRACE"]):
            payload = self.parse_container("brace", "bag", enter_meta=True)
        elif self.at(K["LBRACKET"]):
            payload = self.parse_container("bracket", "list", enter_meta=True)
        elif self.at(K["LPAREN"]):
            self.pos += 1
            self.in_meta_depth += 1
            try:
                if not self.at(K["RPAREN"]):
                    payload = self.parse_value()
                self.expect(K["RPAREN"], "`)`")
            finally:
                self.in_meta_depth -= 1
        return Mount(path=path, ref=False, payload=payload)

    def parse_prefix_decorators(self) -> list[Mount]:
        mounts: list[Mount] = []
        while self.at(K["MOUNT"]):
            mounts.extend(self.parse_decorator())
            saw_comma = False
            while self.at(K["NEWLINE"]) or self.at(K["COMMA"]):
                if self.at(K["COMMA"]):
                    saw_comma = True
                self.pos += 1
            if saw_comma and not self.at(K["MOUNT"]):
                t = self.cur()
                self.diags.add("E0136", "trailing comma after decorator before host", t.line, t.col)
                break
        return mounts

    # -- entries -----------------------------------------------------------
    def parse_entry(self, value_context: bool = False) -> Optional[Entry]:
        prefix: list[Mount] = []
        if self.at(K["MOUNT"]):
            prefix = self.parse_prefix_decorators()
            if self.cur().kind in (K["RBRACE"], K["RBRACKET"], K["RPAREN"], K["EOF"]):
                t = self.cur()
                self.diags.add("E0133", "decorator has no host Entry", t.line, t.col)
                return Entry(mounts=prefix)

        if not value_context and self.at(K["AT"]):
            t = self.cur()
            raise ParseError("E0132", "`@` is only valid as a value-position data reference; use `#[...]` for metadata", t)
        head: Optional[Ref] = None
        typeargs: list[Type] = []
        params: Optional[Container] = None
        if self.starts_head():
            head = self.parse_ref()
            if self.at(K["LANGLE"]):
                typeargs = self.parse_type_args()
        if self.at(K["LPAREN"]):
            if head is None:
                self.diags.add("E0121", "a parameter group needs a head",
                               self.cur().line, self.cur().col)
            params = self.parse_container("paren", "params")
        if head is None and self.cur().kind in (K["COLON"], K["EQUALS"], K["FATARROW"]):
            t = self.cur()
            self.diags.add("E0120", "a headless entry cannot have `:` / `=` / `=>`",
                           t.line, t.col)
        tail = self.parse_tail(head is not None)
        mounts = prefix

        if head is None and params is None and tail is None and not mounts:
            t = self.cur()
            raise ParseError("E0102", "expected an entry", t)

        # In value_context, a bare head with no tail/params/typeargs is a bare Ref value.
        if (value_context and head is not None and tail is None and params is None
                and not typeargs):
            if mounts:
                t = self.cur()
                self.diags.add("E0133", "a bare reference value cannot carry decorators",
                               t.line, t.col)
            tail = Tail("bare", value=head)
            head = None

        if not value_context and self.at(K["MOUNT"]):
            while self.at(K["MOUNT"]):
                if self.in_meta_depth:
                    raise ParseError("E0130", "nested annotations are not allowed", self.cur())
                t = self.cur()
                self.pos += 1
                items = self.parse_metadata_list()
                if any(not m.ref for m in items):
                    raise ParseError("E0135", "trailing metadata must contain only `!ref` references", t)
                mounts.extend(items)

        # Pure scalar values cannot carry decorators (VSL-D048).
        if mounts and head is None and params is None and tail is not None:
            if tail.kind == "bare" and isinstance(tail.value, Scalar):
                t = self.cur()
                self.diags.add("E0133", "a pure scalar value cannot carry decorators",
                               t.line, t.col)

        if head is not None and tail is None and self.cur().kind in (
                K["INT"], K["FLOAT"], K["STRING"], K["IDENT"], K["QIDENT"],
                K["SLASH"], K["DOT"], K["DOTDOT"], K["HASH"]):
            t = self.cur()
            self.diags.add("E0122", "a head cannot be followed by a bare value; use a container or a connective",
                           t.line, t.col)
            self.parse_value()
        self.end_entry()
        return Entry(head=head, typeargs=typeargs, params=params, tail=tail, mounts=mounts)

    def starts_ref(self) -> bool:
        t = self.cur()
        if t.kind in REF_START:
            if t.kind == K["IDENT"] and t.text in ("nan", "inf"):
                return False
            return True
        return False

    def starts_head(self) -> bool:
        return self.starts_ref()

    def end_entry(self) -> None:
        if self.cur().kind in STOP:
            return
        t = self.cur()
        if t.kind == K["MOUNT"]:
            raise ParseError("E0130" if self.in_meta_depth else "E0135", "metadata must precede its host", t)
        if t.kind in TAIL_START:
            raise ParseError("E0110", "an entry has one tail; a second connective is not allowed", t)
        raise ParseError("E0102", f"unexpected token {t.kind} {t.text!r} after entry", t)

    # -- tails -------------------------------------------------------------
    def parse_tail(self, has_head: bool) -> Optional[Tail]:
        if self.match(K["COLON"]):
            typ = self.parse_type()
            init = None
            if self.match(K["EQUALS"]):
                init = Tail("bind", value=self.parse_value())
            elif self.at(K["LBRACE"]):
                init = Tail("bare", value=self.parse_container("brace", "block"))
            elif self.at(K["LBRACKET"]):
                init = Tail("bare", value=self.parse_container("bracket", "list"))
            elif self.at(K["FATARROW"]):
                init = Tail("body", block=self.parse_body())
            return Tail("typed", type=typ, init=init)
        if self.match(K["EQUALS"]):
            return Tail("bind", value=self.parse_value())
        if self.match(K["LARROW"]):
            return Tail("in", value=self.parse_value())
        if self.match(K["RARROW"]):
            targets = None
            block = None
            if self.at(K["LBRACKET"]):
                lst = self.parse_container("bracket", "list")
                targets = [self.entry_ref(e) for e in lst.entries]
                if any(t is None for t in targets):
                    self.diags.add("E0112", "`-> [...]` targets must be references",
                                   self.cur().line, self.cur().col)
                    targets = [t for t in targets if t is not None]
            elif self.starts_head():
                targets = [self.parse_ref()]
            if self.at(K["LBRACE"]):
                block = self.parse_container("brace", "block")
            if targets is None and block is None:
                self.diags.add("E0116", "`->` needs a target or a payload block",
                               self.cur().line, self.cur().col)
            return Tail("out", targets=targets, block=block)
        if self.match(K["BIARROW"]):
            return Tail("inout", targets=[self.parse_ref()])
        if self.at(K["FATARROW"]):
            return Tail("body", block=self.parse_body())
        if self.at(K["LBRACE"]):
            role = "block" if has_head else "object"
            return Tail("bare", value=self.parse_container("brace", role))
        if self.at(K["LBRACKET"]):
            return Tail("bare", value=self.parse_container("bracket", "list"))
        if not has_head and self.starts_value():
            return Tail("bare", value=self.parse_value())
        return None

    def parse_body(self) -> Container:
        self.expect(K["FATARROW"], "`=>`")
        if self.at(K["LBRACKET"]):
            return self.parse_container("bracket", "list")
        return self.parse_container("brace", "block")

    @staticmethod
    def entry_ref(e: Entry) -> Optional[Ref]:
        if e.tail is None and not e.mounts and e.params is None and e.typeargs == []:
            return e.head
        if e.tail is not None and e.tail.kind == "bare" and isinstance(e.tail.value, Ref):
            return e.tail.value
        return None

    def starts_value(self) -> bool:
        t = self.cur()
        if t.kind in (K["INT"], K["FLOAT"], K["STRING"], K["LBRACE"],
                      K["LBRACKET"], K["MOUNT"], K["AT"]):
            return True
        if t.kind == K["IDENT"] and t.text in ("nan", "inf"):
            return True
        return t.kind in REF_START

    # -- containers --------------------------------------------------------
    def check_member(self, entry: Entry, names: set[str], token: Tok) -> None:
        try:
            name = member_name(entry)
        except ValueError as e:
            self.diags.add("E0104", str(e), token.line, token.col)
            return
        if name in names:
            self.diags.add("E0202", f"duplicate member {name}", token.line, token.col)
        names.add(name)

    def parse_container(self, kind: str, role: str, enter_meta: bool = False) -> Container:
        open_kind, close_kind = {
            "brace": (K["LBRACE"], K["RBRACE"]),
            "bracket": (K["LBRACKET"], K["RBRACKET"]),
            "paren": (K["LPAREN"], K["RPAREN"]),
        }[kind]
        open_text = {"brace": "{", "bracket": "[", "paren": "("}[kind]
        close_text = {"brace": "}", "bracket": "]", "paren": ")"}[kind]
        self.expect(open_kind, f"`{open_text}`")
        if enter_meta:
            self.in_meta_depth += 1
        entries: list[Entry] = []
        names: set[str] = set()
        try:
            self.skip_seps()
            while not self.at(close_kind) and not self.at(K["EOF"]):
                start = self.cur()
                entry = self.parse_entry(value_context=role == "list")
                if kind == "brace":
                    self.check_member(entry, names, start)
                entries.append(entry)
                if self.match(K["COMMA"]):
                    self.skip_seps()
                    continue
                if self.at(K["NEWLINE"]):
                    self.skip_seps()
                    continue
                break
            self.expect(close_kind, f"`{close_text}`")
        finally:
            if enter_meta:
                self.in_meta_depth -= 1

        if role == "bag":
            for e in entries:
                if e.head is None:
                    self.diags.add("E0126", "a metadata bag is a member map; entries must be named",
                                   self.cur().line, self.cur().col)
                    continue
                if e.tail is not None and e.tail.kind not in ("bind", "typed"):
                    self.diags.add("E0126", "a metadata bag member must be `name = value` or `name : Type`",
                                   self.cur().line, self.cur().col)
        return Container(kind=kind, role=role, entries=entries)

    # -- references (v0.7 Unified Addressing, VSL-D047) --------------------
    def parse_ref(self) -> Ref:
        scope: Optional[str] = None
        up_levels = 0
        if self.at(K["SLASH"]):
            scope = "/"
            self.pos += 1
        elif self.at(K["DOT"]) and self.peek().kind == K["SLASH"]:
            scope = "./"
            self.pos += 2
        elif self.at(K["DOTDOT"]) and self.peek().kind == K["SLASH"]:
            scope = "../"
            while self.at(K["DOTDOT"]) and self.peek().kind == K["SLASH"]:
                up_levels += 1
                self.pos += 2
        elif self.at(K["DOTDOT"]):
            scope = ".."
            self.pos += 1
        elif self.at(K["DOT"]):
            scope = "."
            self.pos += 1

        parts = [Part(None, *self.parse_seg())]
        if scope in (".", ".."):
            while self.at(K["DOT"]):
                self.pos += 1
                parts.append(Part(".", *self.parse_seg()))
        else:
            while self.at(K["SLASH"]) or self.at(K["DOT"]):
                sep = "/" if self.at(K["SLASH"]) else "."
                self.pos += 1
                parts.append(Part(sep, *self.parse_seg()))
        return Ref(scope, parts, up_levels)

    def parse_seg(self) -> tuple[str, bool, Optional[int]]:
        t = self.cur()
        if t.kind == K["HASH"]:
            self.pos += 1
            it = self.expect(K["INT"], "a list index after `#`")
            if t.end != it.offset or not re.fullmatch(r"0|[1-9][0-9]*", it.text) or it.value >= 0xFFFFFFFF:
                raise ParseError("E0108", "invalid list index", it)
            return "", False, int(it.value)
        if t.kind == K["QIDENT"]:
            name, quoted = t.value, True
        elif t.kind == K["IDENT"]:
            name, quoted = t.text, False
        else:
            self.fail("E0101", "expected a name or `#N`")
        self.pos += 1
        if self.at(K["HASH"]):
            self.fail("E0108", "use a separate `.#N` list segment")
        return name, quoted, None

    # -- types -------------------------------------------------------------
    def parse_type(self) -> Type:
        typ = self.parse_type_atom()
        while self.at(K["LANGLE"]):
            self.pos += 1
            args = self.parse_type_argv(K["RANGLE"])
            self.expect(K["RANGLE"], "`>`")
            typ = TApply(typ, args)
        return typ

    def parse_type_args(self) -> list[Type]:
        self.expect(K["LANGLE"], "`<`")
        args = self.parse_type_argv(K["RANGLE"])
        self.expect(K["RANGLE"], "`>`")
        return args

    def parse_type_argv(self, close: str) -> list[Type]:
        args: list[Type] = []
        if not self.at(close):
            args.append(self.parse_type_arg())
            while self.match(K["COMMA"]):
                if self.at(close):
                    break
                args.append(self.parse_type_arg())
        return args

    def parse_type_arg(self) -> Type:
        if self.cur().kind in (K["IDENT"], K["QIDENT"]) and self.peek().kind == K["COLON"]:
            self.fail("E0113", "type arguments are separated by commas; `K: V` bounds are reserved")
        return self.parse_type()

    def parse_type_atom(self) -> Type:
        if self.at(K["LBRACKET"]):
            self.pos += 1
            elem = self.parse_type()
            if self.at(K["LBRACE"]) and self.looks_like_columns():
                elem = TColumns(elem, self.parse_columns())
            self.expect(K["RBRACKET"], "`]`")
            length = None
            if self.at(K["LBRACKET"]) and self.peek().kind == K["INT"] and self.peek(2).kind == K["RBRACKET"]:
                self.pos += 1
                length = int(self.cur().value); self.pos += 1
                self.expect(K["RBRACKET"], "`]`")
            return TSeq(elem, length)
        if self.at(K["LPAREN"]):
            self.pos += 1
            params: list[Type] = []
            if not self.at(K["RPAREN"]):
                params.append(self.parse_type())
                while self.match(K["COMMA"]):
                    params.append(self.parse_type())
            self.expect(K["RPAREN"], "`)`")
            ret = None
            if self.match(K["RARROW"]):
                ret = self.parse_type()
            return TFunc(params, ret)
        return TNamed(self.parse_ref())

    def looks_like_columns(self) -> bool:
        saved = self.pos
        try:
            self.expect(K["LBRACE"], "`{`")
            if self.cur().kind not in (K["IDENT"], K["QIDENT"]):
                return False
            self.pos += 1
            while self.match(K["COMMA"]):
                if self.at(K["RBRACE"]):
                    break
                if self.cur().kind not in (K["IDENT"], K["QIDENT"]):
                    return False
                self.pos += 1
            return self.at(K["RBRACE"])
        finally:
            self.pos = saved

    def parse_columns(self) -> list[str]:
        self.expect(K["LBRACE"], "`{`")
        names = []
        if not self.at(K["RBRACE"]):
            names.append(self.cur().text if self.cur().kind == K["IDENT"] else self.cur().value)
            self.pos += 1
            while self.match(K["COMMA"]):
                if self.at(K["RBRACE"]):
                    break
                names.append(self.cur().text if self.cur().kind == K["IDENT"] else self.cur().value)
                self.pos += 1
        self.expect(K["RBRACE"], "`}`")
        return names

    # -- values ------------------------------------------------------------
    def parse_value(self) -> Value:
        t = self.cur()
        if t.kind == K["INT"]:
            self.pos += 1
            return Scalar("int", t.value)
        if t.kind == K["FLOAT"]:
            self.pos += 1
            if t.value == float("inf"):
                return Scalar("inf")
            if t.value == float("-inf"):
                return Scalar("neginf")
            return Scalar("float", t.value)
        if t.kind == K["STRING"]:
            self.pos += 1
            return Scalar("string", t.value)
        if t.kind == K["EVAL_OPEN"]:
            self.pos += 1
            ref = self.parse_ref()
            self.expect(K["RBRACE"], "`}`")
            return Scalar("eval", print_ref(ref))
        if t.kind == K["AT"]:
            self.pos += 1
            if t.value:
                loc = t.value
            elif self.at(K["STRING"]):
                loc = self.cur().value
                self.pos += 1
            else:
                raise ParseError("E0132", "expected raw data reference after `@`", t)
            if self.at(K["LPAREN"]):
                self.parse_container("paren", "params")
            if self.match(K["HASH"]):
                digest_tok = self.cur()
                if digest_tok.kind in (K["IDENT"], K["INT"]):
                    self.pos += 1
                    if self.match(K["COLON"]):
                        hex_tok = self.cur()
                        if hex_tok.kind in (K["IDENT"], K["INT"]):
                            self.pos += 1
                        else:
                            raise ParseError("E0132", "expected digest hex after `:`", hex_tok)
                else:
                    raise ParseError("E0132", "expected digest after `#`", digest_tok)
            return Scalar("dataref", loc)
        if t.kind == K["IDENT"] and t.text == "nan":
            self.pos += 1
            return Scalar("nan")
        if t.kind == K["IDENT"] and t.text == "inf":
            self.pos += 1
            return Scalar("inf")
        if t.kind == K["MOUNT"]:
            # Value-position prefix decorators must attach to an inline EntryValue (VSL-D048).
            prefix = self.parse_prefix_decorators()
            if not self.starts_ref():
                self.diags.add("E0133", "value-position decorator requires an inline Entry call (`Name { ... }` / `Name(...)`)",
                               self.cur().line, self.cur().col)
                return self.parse_value()
            head = self.parse_ref()
            typeargs: list[Type] = []
            if self.at(K["LANGLE"]):
                typeargs = self.parse_type_args()
            if self.at(K["LBRACE"]):
                return EntryValue(Entry(head=head, typeargs=typeargs, mounts=prefix,
                                        tail=Tail("bare", value=self.parse_container("brace", "object"))))
            if self.at(K["LBRACKET"]):
                return EntryValue(Entry(head=head, typeargs=typeargs, mounts=prefix,
                                        tail=Tail("bare", value=self.parse_container("bracket", "list"))))
            if self.at(K["LPAREN"]):
                return EntryValue(Entry(head=head, typeargs=typeargs, mounts=prefix,
                                        params=self.parse_container("paren", "params")))
            self.diags.add("E0133", "a bare reference in value position cannot carry decorators",
                           self.cur().line, self.cur().col)
            return head
        if t.kind == K["LBRACE"]:
            return self.parse_container("brace", "object")
        if t.kind == K["LBRACKET"]:
            return self.parse_container("bracket", "list")
        if t.kind in REF_START:
            head = self.parse_ref()
            typeargs = []
            if self.at(K["LANGLE"]):
                typeargs = self.parse_type_args()
            if self.at(K["LBRACE"]):
                return EntryValue(Entry(head=head, typeargs=typeargs,
                                        tail=Tail("bare", value=self.parse_container("brace", "object"))))
            if self.at(K["LBRACKET"]):
                return EntryValue(Entry(head=head, typeargs=typeargs,
                                        tail=Tail("bare", value=self.parse_container("bracket", "list"))))
            if self.at(K["LPAREN"]):
                return EntryValue(Entry(head=head, typeargs=typeargs,
                                        params=self.parse_container("paren", "params")))
            if typeargs:
                self.fail("E0102", "a type application in value position needs a payload")
            return head
        self.fail("E0101", f"expected a value, found {t.kind} {t.text!r}")

    def fail(self, code: str, message: str) -> None:
        raise ParseError(code, message, self.cur())


# ---------------------------------------------------------------------------
# Printer (Canonical v0.7)
# ---------------------------------------------------------------------------


def print_name(name: str, quoted: bool = False) -> str:
    if not quoted and BARE_RE.match(name):
        return name
    return "`" + name.replace("`", "``") + "`"


def print_ref(ref: Ref) -> str:
    if ref.scope == "../":
        out = "../" * max(1, ref.up_levels)
    else:
        out = ref.scope or ""
    for i, p in enumerate(ref.parts):
        if i > 0:
            out += p.sep or "."
        if p.name == "" and p.ordinal is not None:
            out += f"#{p.ordinal}"
        else:
            out += print_name(p.name, p.quoted)
            if p.ordinal is not None:
                raise ValueError("list index cannot have a name")
    return out


def print_scalar(s: Scalar, indent: int = 0) -> str:
    if s.kind == "int":
        return str(s.value)
    if s.kind == "float":
        v = float(s.value)
        if v == 0.0:
            return "0.0"
        r = repr(v)
        if "e" not in r and "E" not in r and "." not in r:
            r += ".0"
        return r
    if s.kind == "string":
        return print_string(s.value, indent)
    if s.kind == "nan":
        return "nan"
    if s.kind == "inf":
        return "inf"
    if s.kind == "neginf":
        return "-inf"
    raise AssertionError(s.kind)


def print_string(value: str, indent: int = 0) -> str:
    if "\n" in value:
        rd = max((len(m) for m in re.findall(r'"+', value)), default=0)
        rs = max((len(m) for m in re.findall(r"'+", value)), default=0)
        need_d = max(3, rd + 1)
        need_s = max(3, rs + 1)
        quote = '"' if need_d <= need_s else "'"
        fence = quote * (need_d if quote == '"' else need_s)
        pad = " " * indent
        body = "\n".join((pad + ln) if ln else "" for ln in value.split("\n"))
        return fence + "\n" + body + "\n" + pad + fence
    d = value.count('"')
    s = value.count("'")
    quote = "'" if s < d else '"'
    out = []
    for ch in value:
        if ch == "\\":
            out.append("\\\\")
        elif ch == quote:
            out.append("\\" + quote)
        elif ch == "\n":
            out.append("\\n")
        elif ch == "\r":
            out.append("\\r")
        elif ch == "\t":
            out.append("\\t")
        else:
            out.append(ch)
    return quote + "".join(out) + quote


def print_type(t: Type) -> str:
    if isinstance(t, TNamed):
        return print_ref(t.ref)
    if isinstance(t, TSeq):
        out = "[" + print_type(t.elem) + "]"
        if t.length is not None:
            out += f"[{t.length}]"
        return out
    if isinstance(t, TApply):
        return print_type(t.base) + "<" + ", ".join(print_type(a) for a in t.args) + ">"
    if isinstance(t, TColumns):
        return print_type(t.elem) + "{" + ", ".join(print_name(n) for n in t.names) + "}"
    if isinstance(t, TFunc):
        return "(" + ", ".join(print_type(p) for p in t.params) + ")" + (
            (" -> " + print_type(t.ret)) if t.ret is not None else "")
    raise AssertionError(t)


OPEN = {"brace": "{", "bracket": "[", "paren": "("}
CLOSE = {"brace": "}", "bracket": "]", "paren": ")"}


def print_metadata_ref(ref: Ref) -> str:
    if ref.scope is None and len(ref.parts) == 1 and not ref.parts[0].quoted and ref.parts[0].name.isdecimal():
        return ref.parts[0].name
    return print_ref(ref)


def render_inline_value(v: Any) -> Optional[str]:
    if isinstance(v, Scalar):
        return print_scalar(v)
    if isinstance(v, Ref):
        return print_ref(v)
    if isinstance(v, Container):
        return render_inline_container(v)
    if isinstance(v, EntryValue):
        return render_inline_entry(v.entry, is_value_entry=True)
    return None


def render_inline_container(c: Container) -> Optional[str]:
    if c.role == "block" and c.entries:
        return None
    if len(c.entries) > 8:
        return None
    parts = []
    for e in c.entries:
        s = render_inline_entry(e)
        if s is None:
            return None
        parts.append(s)
    if c.role == "bag":
        if len(c.entries) > 2:
            return None
        for e in c.entries:
            if e.tail is not None and isinstance(e.tail.value, Container):
                return None
    if c.kind == "bracket":
        for e in c.entries:
            if e.tail is not None and e.tail.kind == "bare" and isinstance(e.tail.value, Container):
                return None
    body = ", ".join(parts)
    if len(body) > 100:
        return None
    if not parts:
        return OPEN[c.kind] + " " + CLOSE[c.kind]
    if c.kind == "brace":
        return OPEN[c.kind] + " " + body + " " + CLOSE[c.kind]
    return OPEN[c.kind] + body + CLOSE[c.kind]


def render_inline_mount(m: Mount) -> Optional[str]:
    if m.ref:
        return "!" + print_metadata_ref(m.path)
    head = print_ref(m.path) if m.path is not None else ""
    if m.payload is None:
        return head
    p = render_inline_value(m.payload)
    if p is None:
        return None
    if isinstance(m.payload, Container) and m.payload.role in ("bag", "list"):
        return head + p
    return head + "(" + p + ")"


def render_inline_entry(e: Entry, is_value_entry: bool = False) -> Optional[str]:
    if not is_value_entry and e.mounts:
        return None
    s = render_annotation(e.mounts, 0) + " " if e.mounts else ""
    if "\n" in s:
        return None
    if e.head is not None:
        s += print_ref(e.head)
        if e.typeargs:
            s += "<" + ", ".join(print_type(a) for a in e.typeargs) + ">"
    if e.params is not None:
        ps = render_inline_container(e.params)
        if ps is None:
            return None
        s += ps
    if e.tail is not None:
        ts = render_inline_tail(e.tail, e.head is not None)
        if ts is None:
            return None
        s += ts
    if len(s) > 100:
        return None
    return s


def render_inline_tail(t: Tail, has_head: bool) -> Optional[str]:
    if t.kind == "typed":
        s = " : " + print_type(t.type)
        if t.init is not None:
            if t.init.kind == "bind":
                v = render_inline_value(t.init.value)
                if v is None:
                    return None
                s += " = " + v
            elif t.init.kind == "bare" and isinstance(t.init.value, Container):
                c = render_inline_container(t.init.value)
                if c is None:
                    return None
                s += " " + c
            elif t.init.kind == "body":
                c = render_inline_container(t.init.block)
                if c is None:
                    return None
                s += " => " + c
            else:
                return None
        return s
    if t.kind == "bind":
        v = render_inline_value(t.value)
        return None if v is None else (" = " if has_head else "= ") + v
    if t.kind == "in":
        v = render_inline_value(t.value)
        return None if v is None else (" <- " if has_head else "<- ") + v
    if t.kind == "out":
        s = (" ->" if has_head else "->")
        if t.targets is not None:
            if len(t.targets) == 1:
                s += " " + print_ref(t.targets[0])
            else:
                s += " [" + ", ".join(print_ref(x) for x in t.targets) + "]"
        if t.block is not None:
            c = render_inline_container(t.block)
            if c is None:
                return None
            s += " " + c
        return s
    if t.kind == "inout":
        return (" <-> " if has_head else "<-> ") + print_ref(t.targets[0])
    if t.kind == "body":
        c = render_inline_container(t.block)
        return None if c is None else (" => " if has_head else "=> ") + c
    if t.kind == "bare":
        v = render_inline_value(t.value)
        if v is None:
            return None
        if isinstance(t.value, Container) and t.value.kind == "brace" and has_head:
            return " " + v
        return v
    return None


# -- multiline rendering ----------------------------------------------------

def render_value(v: Any, indent: int) -> str:
    if isinstance(v, Scalar):
        return print_scalar(v, indent)
    if isinstance(v, Ref):
        return print_ref(v)
    if isinstance(v, Container):
        return render_container(v, indent)
    if isinstance(v, EntryValue):
        return render_entry(v.entry, indent, is_value_entry=True)
    raise AssertionError(type(v))


def render_container(c: Container, indent: int) -> str:
    inline = render_inline_container(c)
    if inline is not None:
        return inline
    open_s, close_s = OPEN[c.kind], CLOSE[c.kind]
    lines = [open_s]
    pad = " " * (indent + 4)
    for e in c.entries:
        body = render_entry(e, indent + 4)
        lines.append(pad + body)
    lines.append(" " * indent + close_s)
    return "\n".join(lines)


def render_mount(m: Mount, indent: int) -> str:
    if m.ref:
        return "!" + print_metadata_ref(m.path)
    head = print_ref(m.path) if m.path is not None else ""
    if m.payload is None:
        return head
    if isinstance(m.payload, Container) and m.payload.role in ("bag", "list"):
        return head + render_container(m.payload, indent)
    return head + "(" + render_value(m.payload, indent) + ")"


def render_metadata_list(mounts: list[Mount], indent: int) -> str:
    parts = [render_inline_mount(m) for m in mounts]
    if None not in parts:
        inline = "[" + ", ".join(parts) + "]"
        if "\n" not in inline and len(inline) + indent <= 100:
            return inline
    pad = " " * indent
    items = [pad + "    " + render_mount(m, indent + 4) for m in mounts]
    return "[\n" + "\n".join(items) + "\n" + pad + "]"


def render_annotation(mounts: list[Mount], indent: int) -> str:
    return "#" + render_metadata_list(mounts, indent)


def render_tail(t: Tail, indent: int, has_head: bool) -> str:
    if t.kind == "typed":
        s = " : " + print_type(t.type)
        if t.init is not None:
            if t.init.kind == "bind":
                s += " = " + render_value(t.init.value, indent)
            elif t.init.kind == "bare" and isinstance(t.init.value, Container):
                s += " " + render_container(t.init.value, indent)
            elif t.init.kind == "body":
                s += " => " + render_container(t.init.block, indent)
        return s
    if t.kind == "bind":
        return (" = " if has_head else "= ") + render_value(t.value, indent)
    if t.kind == "in":
        return (" <- " if has_head else "<- ") + render_value(t.value, indent)
    if t.kind == "out":
        s = (" ->" if has_head else "->")
        if t.targets is not None:
            if len(t.targets) == 1:
                s += " " + print_ref(t.targets[0])
            else:
                s += " [" + ", ".join(print_ref(x) for x in t.targets) + "]"
        if t.block is not None:
            s += " " + render_container(t.block, indent)
        return s
    if t.kind == "inout":
        return (" <-> " if has_head else "<-> ") + print_ref(t.targets[0])
    if t.kind == "body":
        return (" => " if has_head else "=> ") + render_container(t.block, indent)
    if t.kind == "bare":
        v = render_value(t.value, indent)
        if isinstance(t.value, Container) and t.value.kind == "brace" and has_head:
            return " " + v
        return v
    raise AssertionError(t.kind)


def render_entry(e: Entry, indent: int, is_value_entry: bool = False) -> str:
    body = ""
    if e.head is not None:
        body += print_ref(e.head)
        if e.typeargs:
            body += "<" + ", ".join(print_type(a) for a in e.typeargs) + ">"
    if e.params is not None:
        body += render_container(e.params, indent)
    if e.tail is not None:
        body += render_tail(e.tail, indent, e.head is not None)

    if not e.mounts:
        return body
    sep = " " if is_value_entry else "\n" + " " * indent
    return render_annotation(e.mounts, indent) + sep + body


def _render_frame_lines(keyword: str, ref: Ref, mounts: list[Mount]) -> list[str]:
    lines = [render_annotation(mounts, 0)] if mounts else []
    lines.append(f"{keyword} {print_ref(ref)}")
    return lines


def print_document(doc: Document) -> str:
    lines: list[str] = []
    if doc.package is not None:
        lines.extend(_render_frame_lines("package", doc.package, doc.package_mounts))
    for i, u in enumerate(doc.usings):
        um = doc.using_mounts[i] if i < len(doc.using_mounts) else []
        lines.extend(_render_frame_lines("using", u, um))
    if lines and doc.entries:
        lines.append("")
    for e in doc.entries:
        lines.append(render_entry(e, 0))
    if lines and doc.metadata_decls:
        lines.append("")
    for decl in doc.metadata_decls:
        lines.append("!" + print_metadata_ref(decl.head) + " = " + render_metadata_list(decl.mounts, 0))
    text = "\n".join(lines)
    return text + "\n" if text else "\n"


# ---------------------------------------------------------------------------
# API
# ---------------------------------------------------------------------------


def parse_text(text: str, filename: str = "<input>") -> tuple[Document, Diags]:
    toks, tdiags = Tokenizer(text, filename).run()
    diags = Diags()
    diags.items.extend(tdiags.items)
    doc = Parser(toks, diags).parse_document()
    return doc, diags


def canonical(text: str, filename: str = "<input>") -> str:
    doc, diags = parse_text(text, filename)
    if diags.errors():
        raise SystemExit("\n".join(str(d) for d in diags.errors()))
    return print_document(doc)


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------


def main(argv: list[str]) -> int:
    if len(argv) < 2:
        print(__doc__)
        return 2
    cmd = argv[1]
    files = [a for a in argv[2:] if not a.startswith("--")]
    write = "--write" in argv[2:]
    if not files:
        print("no input files", file=sys.stderr)
        return 2

    if cmd == "diff":
        if len(files) != 2:
            print("usage: vsl.py diff OLD_FILE NEW_FILE", file=sys.stderr)
            return 2
        import vsldiff
        with open(files[0], "r", encoding="utf-8") as f:
            d1, e1 = parse_text(f.read(), files[0])
        with open(files[1], "r", encoding="utf-8") as f:
            d2, e2 = parse_text(f.read(), files[1])
        if e1.errors() or e2.errors():
            for d in e1.errors() + e2.errors():
                print(d, file=sys.stderr)
            return 1
        patch = vsldiff.diff_documents(d1, d2)
        print(vsldiff.format_patch(patch))
        return 0

    rc = 0
    for path in files:
        try:
            with open(path, "r", encoding="utf-8") as f:
                text = f.read()
        except OSError as e:
            print(f"error: {e}", file=sys.stderr)
            rc = 1
            continue
        doc, diags = parse_text(text, path)
        if cmd == "check":
            for d in diags.items:
                print(f"{path}:{d.line}:{d.col}: {d.code}: {d.message}", file=sys.stderr)
            if diags.errors():
                rc = 1
            else:
                print(f"{path}: ok ({len(doc.entries)} entries)")
        elif cmd == "ast":
            print(json.dumps(asdict(doc), indent=2, ensure_ascii=False))
        elif cmd == "hash":
            import vsldiff
            h = vsldiff.hash_document(doc)
            print(f"{path}: {h:016x}")
        elif cmd == "fmt":
            if diags.errors():
                for d in diags.errors():
                    print(f"{path}:{d.line}:{d.col}: {d.code}: {d.message}", file=sys.stderr)
                rc = 1
                continue
            out = print_document(doc)
            if write:
                with open(path, "w", encoding="utf-8") as f:
                    f.write(out)
            else:
                sys.stdout.write(out)
        else:
            print(f"unknown command {cmd}", file=sys.stderr)
            return 2
    return rc


if __name__ == "__main__":
    sys.modules.setdefault("vsl", sys.modules[__name__])
    raise SystemExit(main(sys.argv))
