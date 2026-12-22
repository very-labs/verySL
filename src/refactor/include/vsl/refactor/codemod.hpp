#pragma once

#include "vsl/model/arena.hpp"
#include "vsl/model/diff.hpp"
#include "vsl/refactor/workspace_resolve.hpp"

#include <string>
#include <vector>

namespace vsl::refactor {

enum class CodemodOpKind : u8 {
    RenameField = 0,  // rename entry head `match_name` -> `new_name` (optionally scoped by owner type)
    RenameType = 1,   // rename Named type `match_name` -> `new_name`
    RenameMount = 2,  // rename decorator `#[match_name]` -> `#[new_name]`
};

struct CodemodRule {
    std::string id;
    CodemodOpKind kind = CodemodOpKind::RenameField;
    std::string match_owner_type;  // optional owner type filter for RenameField (empty = any)
    std::string match_name;
    std::string new_name;
};

struct CodemodDocResult {
    std::string doc_path;
    size_t replacements = 0;
    Patch forward_patch;
    Patch inverse_patch;
    Model updated_model;
};

struct CodemodReport {
    bool ok = true;
    bool dry_run = false;
    size_t docs_scanned = 0;
    size_t docs_modified = 0;
    size_t total_replacements = 0;
    std::vector<CodemodDocResult> results;
    std::vector<std::string> errors;
};

/// Execute a deterministic batch migration across all documents in `ws`.
/// Computes both forward and inverse patches per modified document; commits to `ws`
/// unless `dry_run == true`.
CodemodReport run_codemod(RefactorWorkspace& ws,
                          const std::vector<CodemodRule>& rules,
                          bool dry_run = false);

/// Atomically undo all document mutations recorded in `report` using stored inverse patches.
bool undo_codemod(RefactorWorkspace& ws, const CodemodReport& report, std::string& err);

}  // namespace vsl::refactor
