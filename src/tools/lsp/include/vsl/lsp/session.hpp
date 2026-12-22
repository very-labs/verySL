#pragma once

#include "vsl/model/arena.hpp"
#include "vsl/model/diff.hpp"
#include "vsl/profile/profile.hpp"
#include "vsl/lsp/cache.hpp"
#include "vsl/rules/pipeline.hpp"
#include "vsl/sema/sema.hpp"
#include "vsl/text/lexer.hpp"

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vsl::lsp {

struct Position {
    u32 line = 0;       // 0-based LSP line
    u32 character = 0;  // 0-based UTF-8 byte/column offset on line
};

struct Range {
    Position start;
    Position end;
};

struct TextChange {
    std::optional<Range> range;  // nullopt = full document replace
    std::string text;
};

/// Fast O(log L) line/column <-> byte-offset mapper.
class LineIndex {
public:
    void rebuild(std::string_view src);
    u32 offset_of(Position pos) const;
    Position position_of(u32 byte_offset) const;
    u32 line_count() const { return static_cast<u32>(line_starts_.size()); }

private:
    std::vector<u32> line_starts_{0};
    u32 total_len_ = 0;
};

struct CompletionItem {
    std::string label;
    std::string type;
    std::string detail;  // e.g. "field (in)" or "preview port (rule_id)"
};

struct DiagnosticItem {
    std::string code;
    std::string location;
    std::string message;
    Range range{};  // 0-based LSP range for editor squiggles
};

struct DefinitionLocation {
    std::string uri;
    Range range{};
    std::string canonical_path;
};

struct WorkspaceSymbolItem {
    std::string name;
    std::string canonical_path;
    std::string container_package;
    std::string type_name;
    std::string uri;
    Range range{};
};

struct TextEditItem {
    Range range{};
    std::string new_text;
};

struct WorkspaceEdit {
    std::map<std::string, std::vector<TextEditItem>> changes;  // uri -> edits
};

struct HoverInfo {
    std::string canonical_path;
    std::string type_name;
    std::string evaluated_value;
    std::unordered_map<std::string, std::string> materialized_fields;
};

struct IncrementalStats {
    u64 total_updates = 0;
    u64 skipped_unchanged_docs = 0;      // identical Merkle hash -> 0 L3/L4 work
    u64 early_cutoff_updates = 0;        // export_hash unchanged -> 0 dependent invalidations
    u64 reanalyzed_docs = 0;             // total L3+L4 executions
    u64 invalidated_dependents = 0;      // dependent docs marked dirty
    u64 lazy_reanalyzed_dependents = 0;  // dirty dependents re-analyzed on demand / sync

    // Incremental latency instrumentation (milliseconds, last operation / totals).
    u64 parse_calls = 0;
    u64 analysis_calls = 0;
    double last_update_ms = 0.0;
    double last_line_index_ms = 0.0;
    double last_lex_ms = 0.0;
    double last_parse_ms = 0.0;
    double last_workspace_ms = 0.0;
    double last_sema_ms = 0.0;
    double last_rules_ms = 0.0;
    double total_parse_ms = 0.0;
    double total_sema_ms = 0.0;
    double total_rules_ms = 0.0;

    // File freshness (stat/hash) instrumentation.
    u64 files_stat_checked = 0;
    u64 files_hash_checked = 0;
    u64 files_parsed = 0;
    u64 files_skipped = 0;
    u64 files_dirty_skipped = 0;

    // Parse path instrumentation.
    u64 incremental_parses = 0;
    u64 full_parses = 0;
    u64 compactions = 0;
    u64 trivia_only_updates = 0;
};

struct ProjectScanStats {
    u64 files = 0;
    u64 cache_hits = 0;
    u64 parsed = 0;
    u64 skipped_open = 0;
    bool snapshot_hit = false;
    bool bundle_hit = false;
};

struct FileStamp {
    std::string path;
    u64 size = 0;
    u64 mtime_ns = 0;
    u64 content_hash = 0;
    u64 model_hash = 0;
    bool valid = false;
    bool disk_deleted = false;
};

struct OpenDoc {
    std::string uri;
    std::string source;
    LineIndex line_index;
    text::LexResult lex;
    Model model;
    text::Diags syntax_diags;
    sema::SemaResult sema_res;
    sema::SemaEntryCache sema_cache;
    std::optional<rules::RuleContext> preview_ctx;
    std::vector<DiagnosticItem> lsp_diags;
    std::vector<u64> root_hashes;   // aligned with model.root_entries
    u64 compacted_entries = 0;      // entries at last full parse/compaction
    u64 model_hash = 0;
    u64 analyzed_profile_gen = 0;
    u64 analyzed_validator_gen = 0;
    u64 analyzed_rule_gen = 0;
    bool dirty = true;
};

/// L5 Language Service / Document Session (zero external dependencies, LSP/JSON-RPC ready).
class DocumentSession {
public:
    DocumentSession();

    profile::ProfileIndex& profile() { return profile_; }
    sema::Workspace& workspace() { return workspace_; }
    sema::ValidationRegistry& validators() { return validators_; }
    rules::RuleRegistry& rules() { return rules_; }
    sema::EvalContext& eval_context() { return eval_ctx_; }

    /// Load a Profile document (`.vsl`) into the session's ProfileIndex.
    bool load_profile_text(std::string_view src, std::vector<profile::ProfileDiag>& diags);

    /// Open or replace a document, running L1 -> L3 -> L4 (R2 Preview).
    void open_document(const std::string& uri, std::string src);

    /// Open an editor buffer, using a content-addressed cache hit when available.
    /// Never writes the buffer into the cache (it may be unsaved).
    void open_document_cached(const std::string& uri, std::string src);

    /// Open a file from disk. stat first; parse only when content changed/unknown.
    bool open_file(const std::string& uri, const std::string& path);

    /// Remember a URI's disk path (e.g. from didOpen) without reading/parsing.
    void note_file_path(const std::string& uri, const std::string& path);

    /// Re-stat a remembered file; if mtime/size changed (or force_hash), hash content
    /// and reload the document when it is clean. Dirty buffers are never overwritten.
    /// Returns true when the document model was replaced.
    bool reload_file_if_changed(const std::string& uri, bool force_hash = false);

    /// Refresh the stamp from disk (used after didSave); does not reload the buffer.
    bool refresh_file_stamp(const std::string& uri);

    /// Handle a deleted watched file: mark dirty buffers, close clean documents.
    void on_watched_file_deleted(const std::string& uri);

    const FileStamp* file_stamp(const std::string& uri) const;

    /// Enable/disable the per-file VSLB shard cache.
    void set_cache_dir(std::string dir) { cache_.set_dir(std::move(dir)); }

    /// Entry-level Sema cache (opt-in, disabled by default).
    ///
    /// Measured with `bench_lsp` (see docs/16 §5.4): the cache is 2.8-3.6x SLOWER
    /// than a fresh analyze on flat scalar documents, and 2.6-15x FASTER on
    /// documents with deep Overlay / `${ref}` chains. Two cheap static heuristics
    /// (decorator+ref density, then cross-root ref density) were tried as an
    /// auto-gate and BOTH failed to predict the win: decorator-only documents have
    /// the highest naive weight yet lose 1.6x, while shallow refs into a shared
    /// base reach weight 1.0 and still lose 1.44x. The win tracks real per-root
    /// sema cost, which only measurement reveals, so there is no auto mode.
    void set_sema_cache_enabled(bool enabled) { sema_cache_enabled_ = enabled; }
    bool sema_cache_enabled() const { return sema_cache_enabled_; }

    /// Recursively index `.vsl` files under root into Workspace, without running
    /// per-document L3/L4 or keeping their Models resident. Cache is used when set.
    ProjectScanStats scan_project(const std::string& root);
    const ProjectCache& project_cache() const { return cache_; }
    ProjectCache& project_cache() { return cache_; }

    /// Incrementally update a document from `changed_line` (1-based).
    /// Applies Merkle hash skip, export-signature early-cutoff, and reverse-dependent invalidation.
    void update_document(const std::string& uri, std::string new_src, u32 changed_line = 1);

    /// Apply LSP incremental `didChange` range edits (or full-text replacement),
    /// rescanning only from the earliest modified line.
    void apply_text_changes(const std::string& uri, const std::vector<TextChange>& changes);

    /// Close a document, removing it from Workspace and invalidating its dependents.
    void close_document(const std::string& uri);

    /// Eagerly re-analyze all currently dirty open documents; returns count re-analyzed.
    size_t sync_dirty_documents();

    /// Check whether an open document is currently marked dirty (or stale vs global generations).
    bool is_dirty(std::string_view uri) const;

    const IncrementalStats& stats() const { return stats_; }
    void reset_stats() { stats_ = {}; }

    /// Apply an L0 structural Patch to an open document and return canonical text.
    std::string apply_delta(const std::string& uri, const Patch& patch);

    /// Fast L1 syntax diagnostics only; does not run L3/L4 or mark the doc clean.
    std::vector<DiagnosticItem> syntax_diagnostics(const std::string& uri) const;

    /// Unified diagnostics (L1 syntax + L3 semantic + L4 rules).
    std::vector<DiagnosticItem> diagnostics(const std::string& uri) const;

    /// Completions for a node: inherited Profile fields + L4 R2 Preview dynamic ports.
    std::vector<CompletionItem> completions(const std::string& uri, std::string_view canonical_path) const;

    /// Position-aware smart completions at 0-based `(line, character)` with incomplete-syntax recovery.
    std::vector<CompletionItem> completions_at(const std::string& uri, Position pos) const;

    /// Hover info for a node (type, evaluated value, Overlay materialized fields).
    std::optional<HoverInfo> hover(const std::string& uri, std::string_view canonical_path) const;

    /// Position-aware hover at 0-based `(line, character)`.
    std::optional<HoverInfo> hover_at(const std::string& uri, Position pos) const;

    /// Go-to-definition (local or cross-file Workspace canonical path).
    std::optional<std::string> definition(const std::string& uri, std::string_view canonical_path) const;

    /// Position-aware go-to-definition returning target URI and 0-based Range.
    std::optional<DefinitionLocation> definition_at(const std::string& uri, Position pos) const;

    /// Project-wide symbol search backed by Workspace's name index (`workspace/symbol`).
    std::vector<WorkspaceSymbolItem> workspace_symbols(std::string_view query,
                                                       size_t limit = 64) const;

    /// LSP 3.17 delta-encoded semantic tokens (`textDocument/semanticTokens/full`).
    /// Legend: 0=namespace, 1=type, 2=decorator, 3=property, 4=variable,
    ///         5=string, 6=number, 7=operator, 8=comment, 9=keyword.
    std::vector<u32> semantic_tokens(const std::string& uri) const;

    /// Find all local and cross-file references to the symbol at `pos` (`textDocument/references`).
    std::vector<DefinitionLocation> references_at(const std::string& uri,
                                                  Position pos,
                                                  bool include_declaration = true) const;

    /// Safe cross-file rename of the symbol at `pos` (`textDocument/rename`).
    ///
    /// Converged on the structural refactor path: validity is decided by
    /// `refactor::RefactorEngine` (the same rules `vsl rename` applies), and the
    /// resulting text edits are VERIFIED to reproduce the plan's model exactly.
    /// A rename that the structural refactor would refuse is refused here too,
    /// so the two entry points cannot drift apart.
    std::optional<WorkspaceEdit> rename_at(const std::string& uri,
                                           Position pos,
                                           std::string_view new_name) const;

    /// Set once when `rename_at` refused for a structural reason; the server
    /// surfaces it to the client as a `window/showMessage`.
    const std::string& last_rename_error() const { return last_rename_error_; }

    /// Change an entry's declared type as a single-token edit.
    ///
    /// Only the type name token is replaced, so comments and formatting
    /// elsewhere in the document are untouched. The edit is verified against the
    /// structural plan exactly like `rename_at`.
    std::optional<WorkspaceEdit> change_type_at(const std::string& uri,
                                                const std::string& target_path,
                                                std::string_view new_type);

    /// Inline an entry in the editor: delete its statement and substitute its
    /// value at every reference token.
    ///
    /// Structural refactors are turned into MINIMAL text edits (span deletion
    /// plus identifier replacement) rather than a whole-document replace, which
    /// would discard the user's comments and formatting. Every result is
    /// verified against the structural plan before it is returned.
    std::optional<WorkspaceEdit> inline_at(const std::string& uri,
                                           const std::string& target_path);

    /// Extract an entry into a new named wrapper block in the editor.
    ///
    /// Inserts the wrapper around the target's statement and rewrites the
    /// references that now need one more path level.
    std::optional<WorkspaceEdit> extract_at(const std::string& uri,
                                            const std::string& target_path,
                                            std::string_view wrapper_name);

    const std::string& last_extract_error() const { return last_extract_error_; }

    /// Move an entry under a different parent in the editor.
    ///
    /// Deletes the statement from its current position, inserts it before the
    /// destination container's closing brace, and rewrites the references whose
    /// path changed.
    std::optional<WorkspaceEdit> move_at(const std::string& uri, const std::string& target_path,
                                         const std::string& new_parent_path);

    const std::string& last_move_error() const { return last_move_error_; }

    /// Set once when `inline_at` refused; cleared on success.
    const std::string& last_inline_error() const { return last_inline_error_; }

    /// Set once when `change_type_at` refused; cleared on success.
    const std::string& last_change_type_error() const { return last_change_type_error_; }

    /// Record a refactor that was just handed to the client, so it can be undone.
    ///
    /// Stores each affected document's text before and after. Undo is refused
    /// when a document no longer matches its recorded post-state, rather than
    /// reverting a document the user has since edited.
    void record_refactor(const std::string& kind, const WorkspaceEdit& edit);

    /// Invert the most recent recorded refactor.
    ///
    /// Returns nullopt when nothing is recorded, or when a document has changed
    /// since the refactor; `last_undo_error()` explains which.
    std::optional<WorkspaceEdit> undo_refactor();

    const std::string& last_undo_error() const { return last_undo_error_; }
    std::size_t undo_depth() const { return undo_stack_.size(); }

    /// Comment-preserving canonical formatter for an open document.
    std::string format_document(const std::string& uri) const;

    /// Append the text edits that substitute changed values between `doc` and
    /// `after`. Shared by `inline_at` and `extract_at`.
    bool collect_value_edits(const OpenDoc& doc, const Model& after,
                             std::vector<TextEditItem>& out, std::string& err) const;

    const OpenDoc* find_document(const std::string& uri) const;

private:
    /// Top-level Entry incremental reparse. Returns false when a safe fallback
    /// (package/using/frame change, unbalanced fragment, missing spans) is needed.
    /// Leading comment/whitespace edits before the first root: keep the Model,
    /// shift spans/diagnostics, and skip parser/Workspace work.
    bool try_trivia_prefix(OpenDoc& doc, std::string_view new_src);

    bool incremental_reparse(OpenDoc& doc, std::string_view new_src,
                             Model& out_model, text::Diags& out_diags,
                             std::vector<u64>& out_root_hashes, u64& out_model_hash);

    /// Install an already parsed Model (cache hit or programmatic open).
    void open_model_document(const std::string& uri, Model model, text::Diags syntax_diags,
                             std::string source);

    bool generations_match(const OpenDoc& doc) const;
    void reanalyze_doc(OpenDoc& doc) const;
    OpenDoc* ensure_analyzed(const std::string& uri) const;
    void mark_dependents_dirty(const std::vector<std::string>& dep_uris);

    profile::ProfileIndex profile_;
    sema::Workspace workspace_;
    sema::ValidationRegistry validators_;
    rules::RuleRegistry rules_;
    sema::EvalContext eval_ctx_;
    mutable std::unordered_map<std::string, OpenDoc> docs_;
    mutable std::string last_rename_error_;
    std::string last_change_type_error_;
    std::string last_inline_error_;
    std::string last_extract_error_;
    std::string last_move_error_;

    struct UndoEntry {
        std::string kind;
        /// uri -> (text before the refactor, text after it)
        std::vector<std::pair<std::string, std::pair<std::string, std::string>>> docs;
    };
    std::vector<UndoEntry> undo_stack_;
    mutable std::string last_undo_error_;
    mutable std::unordered_map<std::string, FileStamp> files_;
    ProjectCache cache_;
    bool sema_cache_enabled_ = false;
    mutable IncrementalStats stats_;
};

}  // namespace vsl::lsp
