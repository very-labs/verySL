# The verySL Language Specification

**Status:** Draft (v0.9.0) · **Normative Grammar:** [`grammar/verysl.ebnf`](../grammar/verysl.ebnf)

This document defines the syntax, static semantics, addressing model, metadata rules, composition semantics, and diagnostic codes of **verySL** (*very Structured Language*). The key words **MUST**, **MUST NOT**, **REQUIRED**, **SHALL**, **SHOULD**, and **MAY** are to be interpreted as described in RFC 2119.

---

## 1. Introduction & Design Principles

verySL is a declarative, static-first structural description language.

1. **Structure over domain semantics.** The core language defines entries, containers, values, references, relations, metadata mounts, and packages. Domain concepts (types, constraints, nodes, pins, workflows, engine assets) are supplied externally via **Schemas**, **Profiles**, and **Rules**.
2. **Static-first validation.** Whenever types, references, connections, constraints, or expansions can be determined statically, conforming tooling checks them before runtime.
3. **Deterministic canonical representation.** Every syntactically valid document lowers to a canonical `Model` with deterministic ordering, addressable paths, lossless `.vslb` binary encoding, and an `XXH3-64` Merkle hash.
4. **No implicit execution.** Relations (`<-`, `->`, `<->`) and ordered bodies (`=>`) record structure and connectivity; the core language does not execute business logic.

---

## 2. Source Code Representation

### 2.1 Encoding & Line Endings
- Source text **MUST** be valid UTF-8.
- Line endings `LF` (`\n`) and `CRLF` (`\r\n`) are accepted and normalized to `LF` for spans and fenced strings.
- Horizontal whitespace (` `, `\t`) separates tokens and carries no semantic significance outside strings and quoted identifiers.

### 2.2 Comments
- Single-line comments begin with `//` and extend to the end of the line.
- Comments are ignored during parsing and do not enter the `Model`.

### 2.3 Reserved Characters
The following ASCII tokens are reserved and **MUST NOT** be used outside strings, quoted identifiers, comments, or defined syntactic forms:

`+`, `-`, `*`, `%`, `&`, `|`, `^`, `~`, `?`, `$`, `@`

(Note: `-` is permitted in numeric literals and `-inf`; `$` is permitted in `${ref}` evaluation references; `@` is unconditionally rejected with `E0132`.)

---

## 3. Lexical Elements

### 3.1 Identifiers
```ebnf
IDENT  = ( letter | "_" ) , { letter | digit | "_" } ;
QIDENT = "`" , { any-char-except-newline | "``" } , "`" ;
name   = IDENT | QIDENT ;
```
- A quoted identifier (`QIDENT`) is a single atomic path segment: `.`, `/`, `#`, `@`, and spaces inside backticks are literal characters.
- Backticks **MUST** pair on the same line; an escaped literal backtick is written `` `` ``.
- Empty (`` `` ``) or unterminated quoted identifiers **MUST** produce `E0107`.

### 3.2 Numeric Literals
```ebnf
INT   = "0" | digit1-9 , { digit } | "0x" , hexdigit , { hexdigit } ;
FLOAT = digit , { digit } , "." , digit , { digit } , [ ( "e" | "E" ) , [ "+" | "-" ] , digit , { digit } ]
      | digit , { digit } , ( "e" | "E" ) , [ "+" | "-" ] , digit , { digit } ;
```
- Decimal integers **MUST NOT** have leading zeros (`01` is `E0108`).
- Hexadecimal literals require at least one hex digit and **MUST** fit in 64 bits (`E0108`).
- Signed decimal integers **MUST** fit in 64-bit signed range (`E0108`).
- Floating-point literals **MUST NOT** begin with `.` (write `0.5`, not `.5`; `E0108`).
- Special IEEE 754 values `nan`, `inf`, and `-inf` are recognized as scalar literals.

### 3.3 String Literals
- Single-quoted (`'...'`) and double-quoted (`"..."`) strings support escape sequences: `\\`, `\"`, `\'`, `\n`, `\r`, `\t`, `\xXX`, `\uXXXX`, `\UXXXXXXXX`.
- Fenced multi-line strings use `"""` or `'''` with optional info-tag and closing margin stripping.

### 3.4 Operators & Delimiters
| Category | Tokens |
|---|---|
| Bindings & relations | `:`, `=`, `<-`, `->`, `<->`, `=>` |
| Addressing | `/`, `.`, `..`, `./`, `../`, `#` |
| Metadata | `#[`, `!` |
| Containers & grouping | `{`, `}`, `[`, `]`, `(`, `)`, `<`, `>` |
| Separators | `,`, `;`, `NEWLINE` |
| Evaluation ref | `${`, `}` |

---

## 4. Document Structure & Frames

```ebnf
document     = { frame } , { member | metadata-decl } , EOF ;
frame        = [ prefix-decorators ] , ( "package" | "using" ) , package-path , [ trailing-ref-decorators ] , NEWLINE ;
package-path = "/" , name , { ( "/" | "." ) , name } ;
```
- Frames (`package` and `using`) **MUST** precede ordinary members and metadata declarations at document top level.
- `package` assigns the document's logical namespace identity, independent of physical file paths.
- `using` imports visible declarations from another package resolved by the host's package index / VFS layer.
- Frames **MAY** carry prefix metadata decorators (`#[!0] package /foo`) or trailing ref-only metadata mounts (`package /foo #[!0]`).
- Duplicate `package` frames produce `E0202`; non-absolute or indexed package paths produce `E0205`.

---

## 5. Entries, Containers & Values

Every declaration, statement, list element, parameter, and flow step is unified as an **Entry**:

```ebnf
member = [ prefix-decorators ] , head , [ params ] , [ tail ] , [ trailing-ref-decorators ] ;
entry  = member | [ prefix-decorators ] , tail , [ trailing-ref-decorators ] ;
```
*(In value context, `trailing-ref-decorators` are disallowed to avoid attachment ambiguity; `E0135`.)*

### 5.1 Containers
- **Object block (`{ ... }`)**: Preserves declaration order. Members **MUST** have names (`E0104`) that are unique within their scope (`E0202`).
- **List (`[ ... ]`)**: Ordered sequence of entries (named or anonymous). Elements are addressed by zero-based `#N`. Repeated names are permitted inside lists. Singletons are **NEVER** implicitly unwrapped.
- **Parameter list (`( ... )`)**: Attached to a head (`E0121` if headless).
- **Separators**: `,`, `;`, or `NEWLINE` separate entries inside containers.

### 5.2 Tails (Bindings, Relations, Bodies)
An entry has at most one tail (`E0110` for a second connective):
- `: Type [ = value | block | list | body ]` — typed declaration (with optional initializer or body).
- `= value` — value or reference binding.
- `<- value` — directed input relation.
- `-> [ arrow-target ] [ block ]` — forward relation with target reference/list and/or callback block (at least one **REQUIRED**; `E0116`).
- `<-> ref` — bidirectional relation between references.
- `=> ( block | list )` — body attached to an entry's head and optional parameters (no implicit execution; commonly interpreted by graph/workflow Profiles as an execution body). Both `{ ... }` and `[ ... ]` preserve declaration order: `=> { ... }` is a **named body** following object rules (unique named members), while `=> [ ... ]` is a **sequential body** following list rules (allows anonymous/repeated calls and bare returns such as `<- Target`, addressed via `#N`).
- Bare `value` — value-position entry (scalars and bare refs cannot carry decorators; `E0133`).

### 5.3 Inline Entry-Values & Evaluation References
- `entry-value = [ prefix-decorators ] , ref , [ "<" type-args ">" ] , ( block | list | params )` allows decorating inline calls in value position (e.g. `B <- #[Doc{ text = "x" }] Clamp { V <- Base }`).
- `${ref}` records an explicit evaluation reference (`ValueKind::Eval`). Parsing does **NOT** eagerly replace `${ref}` with a concrete value.

---

## 6. Addressing & Scope Resolution

### 6.1 Reference Forms
```ebnf
ref         = abs-ref | rel-path | self-ref | outer-ref | bare-ref ;
abs-ref     = "/" , path-body ;
rel-path    = ( "./" | "../" , { "../" } ) , path-body ;
self-ref    = "." , member-body ;
outer-ref   = ".." , member-body ;
bare-ref    = path-body ;
path-body   = seg , { ( "/" | "." ) , seg } ;
member-body = seg , { "." , seg } ;
seg         = name | "#" , decimal-id ;
```
- **List indices** `#N` are atomic segments with no internal whitespace and decimal value `< 4294967295` (`E0108`). Write `.#N` after a member name.
- **Illegal multi-dot prefixes** (`...P` or more dots) **MUST** produce `E0115`.
- **Convention**: Use `/` to navigate namespaces and `.` to navigate object members (e.g. `/project/config.Settings.Queues.#1.Size`). Interleaving `.` and `/` arbitrarily (`A.B/C`) is discouraged.

### 6.2 Scope Lookup Semantics
| Form | Resolution Rule |
|---|---|
| `/pkg/sub.Name` | Absolute lookup from root namespace / package index. |
| `./Name` | Relative to the current package/namespace. |
| `.Member` | Anchored strictly to the current `self` scope (no upward fallback). |
| `..Member` | Smart ancestor lookup: skips `self`, resolves the nearest enclosing scope containing `Member`. |
| `../../Member` | Exact parent walk up the specified number of enclosing scopes. |
| `Name` | Scope-chain lookup: checks `self` first, then enclosing scopes, then imported packages (`using`). |

---

## 7. Metadata Mounts & Declarations

`#[...]` is the **only** metadata mount entry.

### 7.1 Forms
- Inline / category items: `#[ReadOnly]`, `#[Align(16)]`, `#[Range{ min = 0, max = 10 }]`, `#[Choices[1, 2, 3]]`, `#[{ label = "ID" }]`.
- References: `#[!Common]`, `#[!0]`, `#[!/std/meta/theme]`.
- Mixed groups: `#[!Common, ReadOnly]` (expanded in exact source order without sorting).

### 7.2 Placement Rules
1. **Adjacent delimiter**: `#[` **MUST** have no intervening whitespace (`E0132`).
2. **Non-empty**: Empty `#[ ]` is invalid (`E0132`).
3. **Prefix mounts**: Inline and category mounts **MUST** precede their host entry (`E0135`). Prefix groups may span newlines/comments; a dangling comma before the host is `E0136`.
4. **Trailing reference mounts**: Trailing `#[...]` groups are permitted on non-value-context entries **if and only if** every item inside them is a `!ref` reference (`E0135` otherwise). Trailing refs are appended after any prefix mounts on the same host in exact source order.
5. **Valid hosts**: Any named or anonymous Entry (including frames in prefix position, flow nodes, bare `<-`, and inline `entry-value`s). Pure scalars, bare refs in value position, and type positions are **NOT** valid hosts (`E0133`).
6. **No meta on meta**: Metadata payloads are pure data and **MUST NOT** contain nested mounts (`E0130`).

### 7.3 Independent Declarations
```ebnf
metadata-decl = "!" , ( name | decimal-id ) , "=" , metadata-list ;
```
- Declarations live at document top level outside the object tree: they do not occupy root object names or affect `#N` indices.
- `!ref` **MUST NOT** carry a payload (`E0131`).
- Forward references are permitted. Undefined (`E0201`), duplicate, and cyclic declarations are errors.
- Numeric declarations (`!0`) are document-local. Named declarations resolve within the document or same package (when linked); cross-package references use `!/pkg/path`.
- Canonical printing and `.vslb` serialization preserve shared references without duplicating payloads.

---

## 8. Types, Constraints & Composition

### 8.1 Type Expressions
- Named types (`Int`, `Float`, `Text`, `Queue`, `/pkg.Type`).
- Generic type application (`Map<Text, Int>`).
- List types (`[ElemType]`, fixed-length `[ElemType][N]`).
- Function/signature types (`(A, B) -> R`).
- Structural inheritance/instantiation: `Child : Parent { ... }` inherits fields from `Parent`; overriding an existing field writes `Field = Value` without repeating its type.

### 8.2 Schema Policies & Constraints
- `Optional`: field may be absent.
- `Default`: when absent, explicit policy application (`policy.apply`) produces a **new immutable document** containing the default value; validation never mutates the input.
- `Range{ min, max }`: inclusive numeric bounds.
- `Length{ min, max }`: string byte length or list element count bounds.

### 8.3 Layered Composition
- Weak-to-strong merging (`compose`): objects merge field-by-field; lists replace as a whole by default.
- Sparse extraction (`sparse-over`): computes a minimal, replayable overlay relative to a base model.

---

## 9. Binary Wire Format (`.vslb`) & Hashing

- `.vslb` is the canonical, lossless binary encoding of a `Model` (see [`wire-format.md`](wire-format.md)).
- Validated `.vslb` buffers support zero-parse read-only views (including mmap).
- Structural equality and content addressing use deterministic `XXH3-64` Merkle hashes over the canonical `Model`.

---

## 10. Normative Diagnostic Codes

| Range | Stage | Key Codes |
|---|---|---|
| `E0002`–`E0006` | Lexer | Invalid/unexpected characters, unterminated tokens |
| `E0101`–`E0104` | Parser | Unexpected token, unterminated `<...>`, missing name |
| `E0107`–`E0108` | Lexer / Parser | Invalid quoted ident (`E0107`), invalid number/index (`E0108`) |
| `E0110`–`E0116` | Parser / Lexer | Duplicate tail (`E0110`), target/ref errors (`E0112`, `E0113`), illegal `...P` prefix (`E0115`), empty `->` (`E0116`) |
| `E0120`–`E0126` | Parser | Headless entry/params/value errors, invalid metadata bag members |
| `E0130`–`E0136` | Parser | Nested meta (`E0130`), ref payload (`E0131`), invalid meta syntax / `@` (`E0132`), invalid host (`E0133`), illegal trailing meta (`E0135`), dangling comma (`E0136`) |
| `E0199` | Parser | Maximum nesting depth exceeded |
| `E0201`–`E0205` | Sema / Parser | Undefined symbol/ref (`E0201`), duplicate name / `package` (`E0202`), invalid package path (`E0205`) |
| `E0302`–`E0313` | Sema | Type/range/coercion errors, undefined category (`E0305`), decorator merge conflict (`E0306`) |
| `E0401`–`E0402` | Sema / Rules | Invalid rule/expansion target (`E0401`), expansion cycle (`E0402`) |

---

## 11. Conformance Levels

1. **Level 1 (Syntax & Wire)**: Implements `grammar/verysl.ebnf`, lossless `.vsl` ↔ `.vslb`, canonical printing, and `E000x`–`E0199` diagnostics.
2. **Level 2 (Semantic & Package)**: Adds scope resolution, package/VFS linking, metadata declaration resolution, Schema/Profile checking, and `E020x`–`E031x` diagnostics.
3. **Level 3 (Rules, Diff & Sync)**: Adds R1–R4 rule expansion with provenance (`E040x`), structured diff/patch/invert, `compose`/`sparse-over`, and optional live/bind sync modules.
