#pragma once

#include "vsl/model/arena.hpp"
#include "vsl/model/diff.hpp"
#include "vsl/profile/profile.hpp"
#include "vsl/sema/abi.hpp"
#include "vsl/refactor/workspace_resolve.hpp"
#include "vsl/sema/resolve.hpp"

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::refactor {

// ---------------------------------------------------------------------------
// Layer 1: request
// ---------------------------------------------------------------------------

/// What the caller wants. The engine never interprets these fields itself:
/// each `IRefactor` plugin reads what it needs, so adding a refactor kind does
/// not require touching the engine.
struct RefactorRequest {
    std::string kind;  // plugin id, e.g. "rename"
    Model model;       // source document (single-document refactors)
    const profile::ProfileIndex* profile = nullptr;

    /// When set, the refactor spans documents: `model` is ignored and the
    /// workspace is authoritative. Cross-document references are resolved
    /// through `using` imports and absolute package paths.
    const RefactorWorkspace* workspace = nullptr;

    std::string target_path;     // canonical path of the entry being refactored
    std::string new_name;        // rename
    std::string new_type;        // change-type
    std::string new_parent_path; // move
    /// Document holding `new_parent_path`. Empty means the same document as
    /// the target; a different value makes the move cross-document.
    std::string new_parent_doc;
};

// ---------------------------------------------------------------------------
// Layer 2: plan
// ---------------------------------------------------------------------------

/// The result of planning. A plan is data: it can be inspected, rejected,
/// serialized or replayed without any refactor plugin being present.
/// One document's share of a workspace refactor.
struct DocumentPlan {
    std::string doc;
    u64 before_hash = 0;
    u64 after_hash = 0;
    Patch patch;
    std::vector<std::string> rewritten_refs;
    u32 absolute_fallbacks = 0;
};

struct RefactorPlan {
    std::string kind;
    std::string target_path;
    std::string new_path;
    /// Document that declared the refactored entry (workspace refactors).
    std::string target_doc;

    bool ok = false;
    std::string error;

    /// Invertible L0 patch. Applying it to the request's model yields the
    /// refactored document; `invert_patch` against the plan's base model undoes it.
    Patch patch;
    u64 before_hash = 0;
    u64 after_hash = 0;

    /// Canonical paths of entries whose references were rewritten.
    std::vector<std::string> rewritten_refs;
    /// References that had to fall back to an absolute form to stay correct.
    u32 absolute_fallbacks = 0;

    /// ABI impact of applying the plan (primary document for workspace plans).
    sema::ChangeClass abi = sema::ChangeClass::Identical;
    std::vector<std::string> warnings;

    /// Per-document patches for a workspace refactor. Empty for a
    /// single-document plan, which keeps the scalar fields above.
    std::vector<DocumentPlan> documents;
};

// ---------------------------------------------------------------------------
// Layer 3: plugin
// ---------------------------------------------------------------------------

/// One refactor kind. Plugins only produce plans; applying and undoing are the
/// engine's job, so every kind is invertible and ABI-classified for free.
class IRefactor {
public:
    virtual ~IRefactor() = default;
    virtual std::string id() const = 0;
    virtual int priority() const { return 100; }
    virtual bool plan(const RefactorRequest& req, RefactorPlan& out) const = 0;
};

// ---------------------------------------------------------------------------
// Layer 4: registry
// ---------------------------------------------------------------------------

class RefactorRegistry {
public:
    void register_refactor(std::shared_ptr<IRefactor> r);
    bool unregister_refactor(std::string_view id);
    u64 generation() const { return generation_; }
    const std::vector<std::shared_ptr<IRefactor>>& refactors() const { return refactors_; }
    const IRefactor* find(std::string_view id) const;

private:
    std::vector<std::shared_ptr<IRefactor>> refactors_;
    u64 generation_ = 1;
};

/// Registry preloaded with the built-in refactors.
RefactorRegistry builtin_registry();

// ---------------------------------------------------------------------------
// Layer 5: engine
// ---------------------------------------------------------------------------

/// Uniform plan / apply / undo over any registered refactor kind.
class RefactorEngine {
public:
    explicit RefactorEngine(const RefactorRegistry* reg) : reg_(reg) {}

    RefactorPlan plan(const RefactorRequest& req) const;

    /// Apply a plan, verifying the base hash first. Returns false and fills
    /// `err` when the plan does not apply to `base`.
    static bool apply(const RefactorPlan& p, const Model& base, Model& out, std::string& err);

    /// Apply a workspace plan to every document it touches.
    static bool apply_workspace(const RefactorPlan& p, RefactorWorkspace& ws, std::string& err);

    /// Undo a workspace plan.
    ///
    /// Like the single-document `undo`, both workspaces are required: building
    /// the inverse needs the documents as they were before the plan, and
    /// applying it needs the refactored ones.
    static bool undo_workspace(const RefactorPlan& p, const RefactorWorkspace& original,
                               const RefactorWorkspace& refactored, RefactorWorkspace& out,
                               std::string& err);

    /// Undo a plan.
    ///
    /// Both models are required: building the inverse needs the document the
    /// patch was computed from (`original`), and applying it needs the
    /// refactored document. Keeping them as explicit parameters avoids storing
    /// a second copy of the document inside every plan.
    static bool undo(const RefactorPlan& p, const Model& original, const Model& refactored,
                     Model& out, std::string& err);

private:
    const RefactorRegistry* reg_;
};

/// One reference found by exact resolution.
struct ResolvedReference {
    std::string doc;         // document holding the reference
    std::string from_path;   // canonical path of the entry that contains it
    u32 ref_id = 0;          // RefId in that document's model
    std::string ref_text;    // the reference exactly as written
    std::string target_doc;
    std::string target_path;
};

/// Resolve exact references and, optionally, explicit prefixes of descendant references.
std::vector<ResolvedReference> find_references(const RefactorWorkspace& ws,
                                               std::string_view target_doc,
                                               std::string_view target_path,
                                               bool include_prefixes = false);

/// Rename an entry or a metadata declaration (`!name`) and its references.
class RenameRefactor final : public IRefactor {
public:
    std::string id() const override { return "rename"; }
    int priority() const override { return 10; }
    bool plan(const RefactorRequest& req, RefactorPlan& out) const override;
};

/// Built-in: rename across documents.
///
/// Uses the same rules as `RenameRefactor`, but resolution runs through
/// `WorkspaceResolver`, so references in OTHER documents that reach the target
/// through `using` imports or absolute package paths are rewritten too.
class WorkspaceRenameRefactor final : public IRefactor {
public:
    std::string id() const override { return "rename.workspace"; }
    int priority() const override { return 15; }
    bool plan(const RefactorRequest& req, RefactorPlan& out) const override;
};

/// Built-in: change an entry's declared type, preserving its value.
///
/// Refuses when no Profile is supplied (the type cannot be validated) and when
/// the entry has no value to preserve, since a body-only entry has nothing to
/// re-type.
class ChangeTypeRefactor final : public IRefactor {
public:
    std::string id() const override { return "change-type"; }
    int priority() const override { return 30; }
    bool plan(const RefactorRequest& req, RefactorPlan& out) const override;
};

/// Wrap an entry in a named container, retaining `#[Uid]` and updating references.
class ExtractRefactor final : public IRefactor {
public:
    std::string id() const override { return "extract"; }
    int priority() const override { return 40; }
    bool plan(const RefactorRequest& req, RefactorPlan& out) const override;
};

/// Built-in: inline an entry into its references, then delete it.
///
/// The inverse of `extract`. Substitutes the entry's VALUE at every reference
/// site and removes the entry.
///
/// Deliberately conservative, because substituting a value is where a refactor
/// can silently change meaning:
///   - refuses when the entry is referenced from a type, a
///     type argument or an entry head, where "inline the value" has no meaning;
///   - refuses when a site's declared type differs from the entry's, since the
///     substitution would change the site's type;
///   - refuses when the entry holds a block rather than a value.
class InlineRefactor final : public IRefactor {
public:
    std::string id() const override { return "inline"; }
    int priority() const override { return 50; }
    bool plan(const RefactorRequest& req, RefactorPlan& out) const override;
};

/// Built-in: change-type across documents.
///
/// The entry's path does not change, so no reference is rewritten; the
/// workspace variant exists so a tool can address the entry by path without
/// knowing which document declares it.
class WorkspaceChangeTypeRefactor final : public IRefactor {
public:
    std::string id() const override { return "change-type.workspace"; }
    int priority() const override { return 35; }
    bool plan(const RefactorRequest& req, RefactorPlan& out) const override;
};

/// Built-in: extract across documents.
///
/// The target gains one path level, so references to it are rewritten in EVERY
/// document, not just the declaring one.
class WorkspaceExtractRefactor final : public IRefactor {
public:
    std::string id() const override { return "extract.workspace"; }
    int priority() const override { return 45; }
    bool plan(const RefactorRequest& req, RefactorPlan& out) const override;
};

/// Built-in: inline across documents.
///
/// Every reference site in EVERY document is substituted, because the entry can
/// be reached through `using` imports and absolute package paths as well as
/// locally. The same conservative refusals as `inline` apply.
class WorkspaceInlineRefactor final : public IRefactor {
public:
    std::string id() const override { return "inline.workspace"; }
    int priority() const override { return 55; }
    bool plan(const RefactorRequest& req, RefactorPlan& out) const override;
};

/// Move across documents, retaining `#[Uid]` and updating references.
class WorkspaceMoveRefactor final : public IRefactor {
public:
    std::string id() const override { return "move.workspace"; }
    int priority() const override { return 25; }
    bool plan(const RefactorRequest& req, RefactorPlan& out) const override;
};

/// Built-in: move an entry (and its whole subtree) under a different parent.
///
/// Moving changes the canonical path of every descendant, so references to the
/// subtree are rewritten, not just references to the moved entry itself.
class MoveRefactor final : public IRefactor {
public:
    std::string id() const override { return "move"; }
    int priority() const override { return 20; }
    bool plan(const RefactorRequest& req, RefactorPlan& out) const override;
};

}  // namespace vsl::refactor
