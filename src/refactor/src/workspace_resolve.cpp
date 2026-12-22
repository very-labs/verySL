#include "vsl/refactor/workspace_resolve.hpp"

#include "vsl/sema/uid.hpp"

#include <algorithm>

namespace vsl::refactor {

void RefactorWorkspace::add_document(std::string doc_path, Model model) {
    docs_[std::move(doc_path)] = std::move(model);
}

bool RefactorWorkspace::remove_document(std::string_view doc_path) {
    auto it = docs_.find(std::string(doc_path));
    if (it == docs_.end()) return false;
    docs_.erase(it);
    return true;
}

const Model* RefactorWorkspace::find_document(std::string_view doc_path) const {
    auto it = docs_.find(std::string(doc_path));
    return it == docs_.end() ? nullptr : &it->second;
}

Model* RefactorWorkspace::mutable_document(std::string_view doc_path) {
    auto it = docs_.find(std::string(doc_path));
    return it == docs_.end() ? nullptr : &it->second;
}

WorkspaceResolver::WorkspaceResolver(const RefactorWorkspace& ws) {
    for (const auto& [path, model] : ws.documents()) {
        DocInfo info;
        info.model = &model;
        info.resolver = std::make_unique<sema::LocalResolver>(model);
        info.package = (model.package_ref != kNullId) ? model.format_ref(model.package_ref)
                                                      : std::string();
        for (const auto& u : model.usings) {
            if (u.ref != kNullId) info.usings.push_back(model.format_ref(u.ref));
        }
        // Recorded after by_package_ is complete (see below).
        if (!info.package.empty()) {
            auto [it, inserted] = by_package_.emplace(info.package, path);
            if (!inserted) duplicate_packages_.push_back(info.package);
        }
        docs_.emplace(path, std::move(info));
    }
    // A `using` whose package nobody declares cannot be resolved, and skipping
    // it would let resolution fall through to the next using.
    for (const auto& [_, info] : docs_) {
        for (const auto& u : info.usings) {
            if (by_package_.find(u) == by_package_.end()) missing_usings_.push_back(u);
        }
    }
}

const sema::LocalResolver* WorkspaceResolver::resolver_for(std::string_view doc) const {
    auto it = docs_.find(std::string(doc));
    return it == docs_.end() ? nullptr : it->second.resolver.get();
}

const std::string& WorkspaceResolver::package_of(std::string_view doc) const {
    static const std::string kEmpty;
    auto it = docs_.find(std::string(doc));
    return it == docs_.end() ? kEmpty : it->second.package;
}

std::vector<std::string> WorkspaceResolver::documents() const {
    std::vector<std::string> out;
    out.reserve(docs_.size());
    for (const auto& [path, _] : docs_) out.push_back(path);
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<std::string> WorkspaceResolver::missing_usings() const {
    std::vector<std::string> out = missing_usings_;
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::vector<std::string> WorkspaceResolver::duplicate_packages() const {
    std::vector<std::string> out = duplicate_packages_;
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

bool WorkspaceResolver::has(std::string_view doc, std::string_view canonical_path) const {
    const auto* r = resolver_for(doc);
    return r && r->has(canonical_path);
}

bool WorkspaceResolver::resolve(std::string_view doc, std::string_view from_path, u32 ref_id,
                                Target& out) const {
    auto it = docs_.find(std::string(doc));
    if (it == docs_.end()) return false;
    const Model& m = *it->second.model;

    // 1. Same-document resolution wins.
    std::string local;
    if (it->second.resolver->resolve(from_path, ref_id, local)) {
        out.doc = std::string(doc);
        out.path = local;
        return true;
    }

    if (ref_id == kNullId || ref_id >= m.refs.size()) return false;
    const auto& r = m.refs[ref_id];
    const std::vector<std::string> segs = sema::LocalResolver::ref_segments(m, ref_id);

    // 2. An absolute reference names its package explicitly.
    if (r.scope == RefScope::Abs && !segs.empty()) {
        // Find the longest package prefix that some document owns.
        for (size_t n = segs.size(); n > 0; --n) {
            std::string prefix;
            for (size_t i = 0; i < n; ++i) prefix += "/" + segs[i];
            auto pit = by_package_.find(prefix);
            if (pit == by_package_.end()) continue;
            const auto* target_res = resolver_for(pit->second);
            if (!target_res) continue;
            // Resolve the remaining segments from that document's package root.
            std::string cur = prefix;
            bool ok = true;
            for (size_t i = n; i < segs.size(); ++i) {
                const std::string cand = cur + "/" + segs[i];
                if (!target_res->has(cand)) { ok = false; break; }
                cur = cand;
            }
            if (ok) {
                out.doc = pit->second;
                out.path = cur;
                return true;
            }
        }
        return false;
    }

    // 3. Only a BARE reference may fall back to an imported package.
    //
    // `.Member`, `..Parent`, `./A` and `../A` are all anchored to the referring
    // document's own scope, so crossing into an imported package would be wrong.
    // sema::resolve_ref_workspace applies the same rule (it returns nullptr for
    // every scope except Abs and None), and diverging here would make the
    // refactor plan disagree with the reference ranges LSP computes.
    if (r.scope != RefScope::None) return false;
    if (segs.empty()) return false;
    for (const auto& u : it->second.usings) {
        auto pit = by_package_.find(u);
        if (pit == by_package_.end() || pit->second == doc) continue;
        const auto* target_res = resolver_for(pit->second);
        if (!target_res) continue;
        // Resolve from that document's package root.
        std::string cur = u;
        bool ok = true;
        for (const auto& seg : segs) {
            const std::string cand = cur + "/" + seg;
            if (!target_res->has(cand)) { ok = false; break; }
            cur = cand;
        }
        if (ok) {
            out.doc = pit->second;
            out.path = cur;
            return true;
        }
    }
    return false;
}

bool WorkspaceResolver::resolve_text(std::string_view doc, std::string_view from_path,
                                     std::string_view ref_text, Target& out) const {
    auto it = docs_.find(std::string(doc));
    if (it == docs_.end()) return false;
    const Model& m = *it->second.model;
    for (u32 id = 0; id < m.refs.size(); ++id) {
        if (m.format_ref(id) == ref_text) return resolve(doc, from_path, id, out);
    }
    return false;
}

}  // namespace vsl::refactor
