#pragma once

#include "vsl/model/arena.hpp"
#include "vsl/sema/resolve.hpp"

#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vsl::refactor {

/// A set of documents that can reference each other.
///
/// Documents are keyed by an opaque path (a file path or URI); the resolver only
/// uses it to identify documents, never to interpret it.
class RefactorWorkspace {
public:
    void add_document(std::string doc_path, Model model);
    bool remove_document(std::string_view doc_path);
    const Model* find_document(std::string_view doc_path) const;
    Model* mutable_document(std::string_view doc_path);
    const std::unordered_map<std::string, Model>& documents() const { return docs_; }

private:
    std::unordered_map<std::string, Model> docs_;
};

/// Cross-document reference resolution over a `RefactorWorkspace`.
///
/// `sema::LocalResolver` is deliberately document-local: it reports a
/// cross-package reference as unresolved rather than guessing. This layer adds
/// the two ways a reference legitimately crosses a document boundary:
///
///   1. an absolute reference `/pkg/Name` resolves in whichever document owns
///      the package prefix;
///   2. a bare or relative reference resolves in a document whose package is
///      imported by the referring document's `using`.
///
/// Anything else stays unresolved. A refactor refuses to rewrite a reference it
/// cannot resolve, so an unresolved edge is a hard stop rather than a guess.
class WorkspaceResolver {
public:
    struct Target {
        std::string doc;   // document path
        std::string path;  // canonical path inside that document
    };

    explicit WorkspaceResolver(const RefactorWorkspace& ws);

    /// Resolve `ref_id` read from `from_path` inside `doc`.
    bool resolve(std::string_view doc, std::string_view from_path, u32 ref_id,
                 Target& out) const;

    /// Resolve a reference by its text, for callers that do not hold the ref id.
    bool resolve_text(std::string_view doc, std::string_view from_path,
                      std::string_view ref_text, Target& out) const;

    bool has(std::string_view doc, std::string_view canonical_path) const;
    const sema::LocalResolver* resolver_for(std::string_view doc) const;
    const std::string& package_of(std::string_view doc) const;
    std::vector<std::string> documents() const;

    /// `using` targets whose package is not present in the workspace, sorted.
    ///
    /// Resolution walks a document's `using` list in order and takes the first
    /// package that both exists in the workspace and provides the name. If a
    /// `using` names a package the workspace does not contain, it is skipped and
    /// resolution silently falls through to the NEXT one, which can pick a
    /// different entry with the same name. Refactors must refuse rather than
    /// accept an answer that depends on which documents happen to be loaded.
    std::vector<std::string> missing_usings() const;

    /// Packages declared by more than one document, sorted.
    ///
    /// A duplicate makes package-based resolution ambiguous, and which document
    /// wins would otherwise depend on unordered_map iteration order. Refactors
    /// refuse to plan when this is non-empty rather than pick one arbitrarily.
    std::vector<std::string> duplicate_packages() const;

private:
    struct DocInfo {
        const Model* model = nullptr;
        std::unique_ptr<sema::LocalResolver> resolver;
        std::string package;
        std::vector<std::string> usings;
    };

    std::unordered_map<std::string, DocInfo> docs_;
    /// package path -> document path
    std::unordered_map<std::string, std::string> by_package_;
    std::vector<std::string> duplicate_packages_;
    std::vector<std::string> missing_usings_;
};

}  // namespace vsl::refactor
