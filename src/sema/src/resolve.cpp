#include "vsl/sema/resolve.hpp"

#include "vsl/sema/uid.hpp"

namespace vsl::sema {

namespace {

std::string parent_of(const std::string& path) {
    const size_t slash = path.rfind('/');
    if (slash == std::string::npos || slash == 0) return std::string();
    return path.substr(0, slash);
}

}  // namespace

LocalResolver::LocalResolver(const Model& m) : m_(m) {
    for (const auto& w : walk_entries(m)) by_path_[w.canonical_path] = w.entry_id;
}

bool LocalResolver::has(std::string_view canonical_path) const {
    return by_path_.find(std::string(canonical_path)) != by_path_.end();
}

std::vector<std::string> LocalResolver::ref_segments(const Model& m, u32 ref_id) {
    std::vector<std::string> parts;
    if (ref_id == kNullId || ref_id >= m.refs.size()) return parts;
    const auto& r = m.refs[ref_id];
    parts.reserve(r.parts_cnt);
    for (u32 i = 0; i < r.parts_cnt; ++i) {
        const auto& p = m.parts[m.chld[r.parts_off + i]];
        parts.push_back(m.format_part(p));
    }
    return parts;
}

bool LocalResolver::resolve(std::string_view from_path, u32 ref_id, std::string& out) const {
    if (ref_id == kNullId || ref_id >= m_.refs.size()) return false;
    const auto& r = m_.refs[ref_id];
    const std::vector<std::string> parts = ref_segments(m_, ref_id);
    if (parts.empty()) return false;

    auto walk_from = [&](const std::string& scope) -> bool {
        std::string cur = scope;
        for (const auto& seg : parts) {
            const std::string cand = cur.empty() ? ("/" + seg) : (cur + "/" + seg);
            if (!has(cand)) return false;
            cur = cand;
        }
        out = cur;
        return true;
    };

    const std::string pkg =
        (m_.package_ref != kNullId) ? m_.format_ref(m_.package_ref) : std::string();
    const std::string cur_scope = parent_of(std::string(from_path));

    switch (r.scope) {
        case RefScope::Abs: {
            std::string absolute;
            for (const auto& seg : parts) absolute += "/" + seg;
            if (!has(absolute)) return false;
            out = std::move(absolute);
            return true;
        }
        case RefScope::RelSelf:
            return walk_from(pkg);
        case RefScope::Self:
            return walk_from(cur_scope);
        case RefScope::Outer: {
            std::string scope = parent_of(cur_scope);
            while (true) {
                if (walk_from(scope)) return true;
                if (scope.empty()) return false;
                scope = parent_of(scope);
            }
        }
        case RefScope::RelParent: {
            std::string scope = cur_scope;
            for (u32 k = 0; k < r.up_levels; ++k) {
                if (scope.empty()) return false;
                scope = parent_of(scope);
            }
            return walk_from(scope);
        }
        case RefScope::None: {
            std::string scope = cur_scope;
            while (true) {
                if (walk_from(scope)) return true;
                if (scope.empty()) return false;
                scope = parent_of(scope);
            }
        }
    }
    return false;
}

}  // namespace vsl::sema
