# verySL VSCode / Cursor Extension

Lightweight IDE frontend connecting to `vsl lsp` over stdio.

## Features
- Incremental diagnostics (`textDocumentSync: 2`, syntax on edit, full on save/pull)
- Semantic tokens highlighting (`textDocument/semanticTokens/full`) + TextMate fallback
- Context-aware completions (`:`, `#[`, `#[!`, `using`, `->`, `${.`, Profile fields, R2 Preview ports)
- Hover, Go-to-Definition, Cross-file Find References & Rename, Workspace Symbol Search, Canonical Formatting
- Project shard / preamble / snapshot / mmap bundle cache

## Usage
1. Build `vsl` CLI (`cmake --build build --target vsl`).
2. In this folder: `npm install && npm run compile`.
3. Set `verysl.serverPath` to your `vsl` binary path if it is not on `PATH`.
