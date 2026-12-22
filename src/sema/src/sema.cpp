#include "vsl/sema/resolve.hpp"
#include "vsl/sema/sema.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/model/xxh3.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <optional>
#include <queue>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <unordered_map>
#include <unordered_set>

namespace vsl::sema {

std::string EvalValue::to_string() const {
    switch (kind) {
        case EvalKind::None: return {};
        case EvalKind::Int: return std::to_string(int_val);
        case EvalKind::Float: {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.17g", float_val);
            return std::string(buf);
        }
        case EvalKind::Bool: return bool_val ? "true" : "false";
        case EvalKind::String:
        case EvalKind::Ref: return str_val;
    }
    return {};
}

std::optional<std::string_view> Graph::local_key(std::string_view canonical_path) const {
    if (package.empty()) return canonical_path;
    if (canonical_path.size() < package.size()) return std::nullopt;
    if (canonical_path.compare(0, package.size(), package) != 0) return std::nullopt;
    if (canonical_path.size() > package.size() && package != "/" &&
        canonical_path[package.size()] != '/') {
        return std::nullopt;
    }
    return canonical_path.substr(package.size());
}

bool Graph::lookup(std::string_view canonical_path, u32& out) const {
    const auto key = local_key(canonical_path);
    if (!key) return false;
    auto it = path_to_node.find(std::string(*key));
    if (it == path_to_node.end()) return false;
    out = it->second;
    return true;
}

const GraphNode* Graph::find_node(std::string_view canonical_path) const {
    u32 id = 0;
    if (!lookup(canonical_path, id)) return nullptr;
    return &nodes[id];
}

std::vector<const GraphEdge*> Graph::outgoing(u32 node_id) const {
    std::vector<const GraphEdge*> out;
    for (const auto& e : edges) {
        if (e.from_node == node_id) out.push_back(&e);
    }
    return out;
}

std::vector<const GraphEdge*> Graph::incoming(u32 node_id) const {
    std::vector<const GraphEdge*> out;
    for (const auto& e : edges) {
        if (e.to_node == node_id) out.push_back(&e);
    }
    return out;
}

std::vector<std::string> Graph::detect_cycles() const {
    std::vector<int> state(nodes.size(), 0);
    std::vector<std::vector<u32>> adj(nodes.size());
    for (const auto& e : edges) {
        if (e.from_node != 0 && e.to_node != 0) {
            adj[e.from_node].push_back(e.to_node);
        }
    }
    std::vector<std::string> cycle_nodes;
    auto dfs = [&](auto&& self, u32 u) -> void {
        state[u] = 1;
        for (u32 v : adj[u]) {
            if (state[v] == 1) {
                cycle_nodes.push_back(nodes[u].canonical_path + " -> " + nodes[v].canonical_path);
            } else if (state[v] == 0) {
                self(self, v);
            }
        }
        state[u] = 2;
    };
    for (u32 i = 1; i < nodes.size(); ++i) {
        if (state[i] == 0) dfs(dfs, i);
    }
    return cycle_nodes;
}

// ---------------------------------------------------------------------------
// ValidationRegistry
// ---------------------------------------------------------------------------

void ValidationRegistry::register_rule(std::shared_ptr<IValidationRule> rule) {
    if (!rule) return;
    unregister_rule(rule->id());
    rules_.push_back(std::move(rule));
    std::sort(rules_.begin(), rules_.end(), [](const auto& a, const auto& b) {
        if (a->priority() != b->priority()) return a->priority() < b->priority();
        return a->id() < b->id();
    });
    ++generation_;
}

bool ValidationRegistry::unregister_rule(std::string_view id) {
    auto it = std::remove_if(rules_.begin(), rules_.end(),
                             [&](const auto& r) { return r->id() == id; });
    if (it == rules_.end()) return false;
    rules_.erase(it, rules_.end());
    ++generation_;
    return true;
}

namespace {

bool decode_single_utf8_codepoint(std::string_view s, u32& cp) {
    if (s.empty()) return false;
    u8 b0 = static_cast<u8>(s[0]);
    if (b0 < 0x80u) {
        if (s.size() != 1) return false;
        cp = b0;
        return true;
    }
    if ((b0 & 0xE0u) == 0xC0u) {
        if (s.size() != 2) return false;
        cp = ((b0 & 0x1Fu) << 6) | (static_cast<u8>(s[1]) & 0x3Fu);
        return true;
    }
    if ((b0 & 0xF0u) == 0xE0u) {
        if (s.size() != 3) return false;
        cp = ((b0 & 0x0Fu) << 12) | ((static_cast<u8>(s[1]) & 0x3Fu) << 6) |
             (static_cast<u8>(s[2]) & 0x3Fu);
        return true;
    }
    if ((b0 & 0xF8u) == 0xF0u) {
        if (s.size() != 4) return false;
        cp = ((b0 & 0x07u) << 18) | ((static_cast<u8>(s[1]) & 0x3Fu) << 12) |
             ((static_cast<u8>(s[2]) & 0x3Fu) << 6) | (static_cast<u8>(s[3]) & 0x3Fu);
        return true;
    }
    return false;
}

bool check_int_range(std::string_view type_name, i64 v) {
    if (type_name == "byte" || type_name == "uint8") return v >= 0 && v <= 255;
    if (type_name == "int8") return v >= -128 && v <= 127;
    if (type_name == "int16") return v >= -32768 && v <= 32767;
    if (type_name == "uint16") return v >= 0 && v <= 65535;
    if (type_name == "int32") return v >= -2147483648LL && v <= 2147483647LL;
    if (type_name == "uint32") return v >= 0 && v <= 4294967295LL;
    if (type_name == "int64") return true;
    if (type_name == "uint64") return v >= 0;
    return true;
}

profile::Connective tail_to_connective(TailKind k) {
    switch (k) {
        case TailKind::Typed: return profile::Connective::Typed;
        case TailKind::Bind: return profile::Connective::Bind;
        case TailKind::In: return profile::Connective::In;
        case TailKind::Out: return profile::Connective::Out;
        case TailKind::InOut: return profile::Connective::InOut;
        case TailKind::Body: return profile::Connective::Body;
        case TailKind::Bare: return profile::Connective::Bare;
    }
    return profile::Connective::Bare;
}

std::string declared_type_name(const Model& m, const EntryRec& e) {
    if (e.tail == kNullId) return {};
    const auto& t = m.tails[e.tail];
    if (t.kind != TailKind::Typed || t.a == kNullId) return {};
    const auto& tr = m.types[t.a];
    if (tr.kind == TypeKind::Named) return m.format_ref(tr.a);
    return {};
}

std::string value_repr(const Model& m, u32 vid) {
    if (vid == kNullId) return {};
    const auto& v = m.values[vid];
    switch (v.kind) {
        case ValueKind::Int: return std::to_string(static_cast<i64>(v.payload));
        case ValueKind::Float: {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.17g", std::bit_cast<double>(v.payload));
            return std::string(buf);
        }
        case ValueKind::String: return std::string(m.str(static_cast<u32>(v.payload)));
        case ValueKind::Ref: return m.format_ref(static_cast<u32>(v.payload));
        case ValueKind::Eval: return "${" + m.format_ref(static_cast<u32>(v.payload)) + "}";
        default: return {};
    }
}

EvalValue value_to_eval(const Model& m, u32 vid) {
    if (vid == kNullId) return {};
    const auto& v = m.values[vid];
    switch (v.kind) {
        case ValueKind::Int: return EvalValue::from_int(static_cast<i64>(v.payload));
        case ValueKind::Float: return EvalValue::from_float(std::bit_cast<double>(v.payload));
        case ValueKind::String: return EvalValue::from_string(std::string(m.str(static_cast<u32>(v.payload))));
        case ValueKind::Ref: {
            std::string s = m.format_ref(static_cast<u32>(v.payload));
            if (s == "true") return EvalValue::from_bool(true);
            if (s == "false") return EvalValue::from_bool(false);
            EvalValue ev;
            ev.kind = EvalKind::Ref;
            ev.str_val = std::move(s);
            return ev;
        }
        default: return {};
    }
}

std::string join_pkg_path(const std::string& base, const std::string& seg) {
    if (base.empty()) return "/" + seg;
    if (base.back() == '/') return base + seg;
    return base + "/" + seg;
}

}  // namespace

// ---------------------------------------------------------------------------
// Workspace (incremental dependency graph + Merkle / export-signature hashing)
// ---------------------------------------------------------------------------

namespace {

std::string_view short_name_of(std::string_view cpath) {
    size_t slash = cpath.rfind('/');
    return (slash == std::string_view::npos) ? cpath : cpath.substr(slash + 1);
}

u64 hash_metadata(const Model& model) {
    if (model.metadata_decls.empty()) return 0;
    u64 hash = 0x4d455441;
    for (u32 id : model.metadata_decls) {
        hash = xxh3_64(std::to_string(hash_entry(model, id)), hash);
    }
    return hash;
}

bool icase_contains(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) return true;
    if (needle.size() > haystack.size()) return false;
    for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        bool ok = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            unsigned char a = static_cast<unsigned char>(haystack[i + j]);
            unsigned char b = static_cast<unsigned char>(needle[j]);
            if (a >= 'A' && a <= 'Z') a = static_cast<unsigned char>(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = static_cast<unsigned char>(b - 'A' + 'a');
            if (a != b) { ok = false; break; }
        }
        if (ok) return true;
    }
    return false;
}

}  // namespace

std::vector<std::string> Workspace::collect_transitive_dependents_for_pkgs(
    const std::vector<std::string>& pkgs,
    std::string_view exclude_doc) const {
    std::unordered_set<std::string> visited_docs;
    std::unordered_set<std::string> visited_pkgs;
    std::queue<std::string> pkg_q;
    std::vector<std::string> out;

    for (const auto& p : pkgs) {
        if (!p.empty() && visited_pkgs.insert(p).second) {
            pkg_q.push(p);
        }
    }

    while (!pkg_q.empty()) {
        std::string cur_pkg = std::move(pkg_q.front());
        pkg_q.pop();
        auto it = pkg_importers_.find(cur_pkg);
        if (it == pkg_importers_.end()) continue;
        for (const auto& dep_doc : it->second) {
            if (dep_doc == exclude_doc) continue;
            if (!visited_docs.insert(dep_doc).second) continue;
            out.push_back(dep_doc);
            if (auto dit = docs_.find(dep_doc); dit != docs_.end()) {
                if (!dit->second.package.empty() &&
                    visited_pkgs.insert(dit->second.package).second) {
                    pkg_q.push(dit->second.package);
                }
            }
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

Workspace::DocUpdateResult Workspace::update_document(const std::string& doc_id, const Model& m) {
    const auto hashes = compute_hashes(m);
    std::vector<u64> root_hashes;
    root_hashes.reserve(m.root_entries.size());
    for (u32 eid : m.root_entries) {
        root_hashes.push_back(eid < hashes.entry_hashes.size() ? hashes.entry_hashes[eid] : 0);
    }
    return update_document_hashed(doc_id, m, hashes.model_hash, root_hashes);
}

Workspace::DocUpdateResult Workspace::update_document_hashed(
    const std::string& doc_id, const Model& m, u64 model_hash,
    const std::vector<u64>& root_hashes) {
    DocUpdateResult res;
    const u64 new_model_hash = model_hash;

    auto existing_it = docs_.find(doc_id);
    if (existing_it != docs_.end() && existing_it->second.model_hash == new_model_hash) {
        res.model_changed = false;
        res.export_changed = false;
        return res;
    }

    std::string old_pkg;
    u64 old_export_hash = 0;
    bool had_old = false;
    std::vector<RootExport> old_exports;

    if (existing_it != docs_.end()) {
        had_old = true;
        old_pkg = existing_it->second.package;
        old_export_hash = existing_it->second.export_hash;
        old_exports = std::move(existing_it->second.root_exports);

        if (!old_pkg.empty()) {
            if (auto pit = pkg_to_docs_.find(old_pkg); pit != pkg_to_docs_.end()) {
                pit->second.erase(doc_id);
                if (pit->second.empty()) pkg_to_docs_.erase(pit);
            }
        }
        for (const auto& upkg : existing_it->second.using_pkgs) {
            if (auto iit = pkg_importers_.find(upkg); iit != pkg_importers_.end()) {
                iit->second.erase(doc_id);
                if (iit->second.empty()) pkg_importers_.erase(iit);
            }
        }
    }

    DocRecord rec;
    rec.doc_id = doc_id;
    rec.package = (m.package_ref != kNullId) ? m.format_ref(m.package_ref) : std::string();
    rec.model_hash = new_model_hash;

    for (const auto& u : m.usings) {
        if (u.ref != kNullId) {
            std::string upkg = m.format_ref(u.ref);
            if (!upkg.empty()) {
                rec.using_pkgs.push_back(upkg);
                pkg_importers_[upkg].insert(doc_id);
            }
        }
    }
    if (!rec.package.empty()) pkg_to_docs_[rec.package].insert(doc_id);

    if (!m.metadata_decls.empty()) {
        auto metadata = std::make_shared<Model>();
        metadata->package_ref = metadata->clone_ref_from(m, m.package_ref);
        for (u32 id : m.metadata_decls) {
            metadata->metadata_decls.push_back(metadata->clone_entry_from(m, id));
            ++rec.metadata_counts[m.format_ref(m.entries[id].head)];
        }
        rec.metadata = std::move(metadata);
    }
    for (const auto& mount : m.mounts) {
        if (!mount.is_ref || m.refs[mount.path].scope != RefScope::Abs) continue;
        const auto path = m.format_ref(mount.path);
        const auto slash = path.rfind('/');
        if (slash == 0 || slash == std::string::npos) continue;
        const auto pkg = path.substr(0, slash);
        if (pkg_importers_[pkg].insert(doc_id).second) rec.using_pkgs.push_back(pkg);
    }

    std::vector<std::pair<std::string, u32>> new_roots;
    new_roots.reserve(m.root_entries.size());
    for (const auto& item : m.scope_children(m.root_entries, kNullId)) {
        new_roots.emplace_back(join_pkg_path(rec.package, m.scope_name(item)), item.entry_id);
    }
    auto remove_shard_symbols = [&](const RootExport& shard) {
        for (const auto& key : shard.symbol_keys) {
            auto sit = symbols_.find(key);
            if (sit != symbols_.end() && sit->second.doc_id == doc_id) {
                unindex_symbol_name(key);
                symbols_.erase(sit);
            }
        }
    };
    auto collect_shard = [&](RootExport& shard, u32 root_eid, const std::string& root_path) {
        auto visit = [&](auto&& self, u32 cur_eid, const std::string& cpath) -> void {
            const auto& e = m.entries[cur_eid];
            ExportedSymbol sym;
            sym.doc_id = doc_id;
            sym.package = rec.package;
            sym.canonical_path = cpath;
            sym.type_name = declared_type_name(m, e);
            sym.value = value_to_eval(m, m.value_of_entry(e));
            shard.symbol_keys.push_back(cpath);
            symbols_[cpath] = std::move(sym);
            index_symbol_name(cpath);

            const auto& s = symbols_[cpath];
            const auto& row = shard.export_rows.emplace_back(cpath + "|" + s.type_name + "|" +
                std::to_string(static_cast<int>(s.value.kind)) + "|" + s.value.to_string());
            const u64 h1 = xxh3_64(row, 0x56534C455850ull);
            const u64 h2 = xxh3_64(row, 0x56534C455850ull ^ 0x9E3779B97F4A7C15ull);
            shard.row_sum1 += h1;
            shard.row_xor1 ^= h1;
            shard.row_sum2 += h2;
            shard.row_xor2 ^= h2;

            const auto children = m.container_entries(m.body_container_of(e));
            for (const auto& item : m.scope_children(children, cur_eid)) {
                self(self, item.entry_id, join_pkg_path(cpath, m.scope_name(item)));
            }
        };
        visit(visit, root_eid, root_path);
    };

    const bool same_shape = had_old && old_pkg == rec.package &&
                            old_exports.size() == new_roots.size() &&
                            root_hashes.size() == new_roots.size();
    bool path_stable = same_shape;
    if (same_shape) {
        for (size_t i = 0; i < new_roots.size(); ++i) {
            if (old_exports[i].path != new_roots[i].first) {
                path_stable = false;
                break;
            }
        }
    }

    if (same_shape && path_stable) {
        // Common edit: vector-aligned reuse. Only changed slots are re-walked.
        rec.root_exports.reserve(new_roots.size());
        for (size_t i = 0; i < new_roots.size(); ++i) {
            RootExport old = std::move(old_exports[i]);
            const u64 new_hash = root_hashes[i];
            if (old.root_hash == new_hash) {
                rec.root_exports.push_back(std::move(old));
                continue;
            }
            res.changed_entries.push_back(old.path);
            remove_shard_symbols(old);
            RootExport shard;
            shard.path = std::move(old.path);
            shard.root_hash = new_hash;
            collect_shard(shard, new_roots[i].second, shard.path);
            rec.root_exports.push_back(std::move(shard));
        }
    } else {
        // Structural change: full canonical naming; all old symbols are replaced.
        for (const auto& shard : old_exports) remove_shard_symbols(shard);
        rec.root_exports.reserve(new_roots.size());
        for (size_t i = 0; i < new_roots.size(); ++i) {
            RootExport shard;
            shard.path = new_roots[i].first;
            shard.root_hash = i < root_hashes.size() ? root_hashes[i] : 0;
            collect_shard(shard, new_roots[i].second, shard.path);
            rec.root_exports.push_back(std::move(shard));
        }

        std::unordered_map<std::string, u64> old_by_path;
        old_by_path.reserve(old_exports.size() * 2 + 1);
        for (const auto& shard : old_exports) old_by_path[shard.path] = shard.root_hash;
        std::unordered_set<std::string> new_paths;
        new_paths.reserve(new_roots.size() * 2 + 1);
        for (const auto& shard : rec.root_exports) {
            new_paths.insert(shard.path);
            auto oit = old_by_path.find(shard.path);
            if (oit == old_by_path.end() || oit->second != shard.root_hash) {
                res.changed_entries.push_back(shard.path);
            }
        }
        for (const auto& shard : old_exports) {
            if (new_paths.find(shard.path) == new_paths.end()) {
                res.changed_entries.push_back(shard.path);
            }
        }
    }
    std::sort(res.changed_entries.begin(), res.changed_entries.end());

    u64 row_count = 0, sum1 = 0, xor1 = 0, sum2 = 0, xor2 = 0;
    for (const auto& shard : rec.root_exports) {
        row_count += shard.export_rows.size();
        sum1 += shard.row_sum1;
        xor1 ^= shard.row_xor1;
        sum2 += shard.row_sum2;
        xor2 ^= shard.row_xor2;
    }
    std::string sig = rec.package;
    sig.push_back('\n');
    sig += std::to_string(row_count);
    sig.push_back(':');
    sig += std::to_string(sum1);
    sig.push_back(':');
    sig += std::to_string(xor1);
    sig.push_back(':');
    sig += std::to_string(sum2);
    sig.push_back(':');
    sig += std::to_string(xor2);
    if (rec.metadata) sig += ":!" + std::to_string(hash_metadata(m));
    rec.export_hash = xxh3_64(sig, 0x56534C455850ull);

    const bool export_same = had_old && (old_export_hash == rec.export_hash) &&
                             (old_pkg == rec.package);
    res.model_changed = true;
    res.export_changed = !export_same;

    std::string new_pkg = rec.package;
    docs_[doc_id] = std::move(rec);

    if (res.export_changed) {
        ++generation_;
        std::vector<std::string> affected_pkgs;
        if (!old_pkg.empty()) affected_pkgs.push_back(old_pkg);
        if (!new_pkg.empty() && new_pkg != old_pkg) affected_pkgs.push_back(new_pkg);
        res.invalidated_dependents = collect_transitive_dependents_for_pkgs(affected_pkgs, doc_id);
    }
    return res;
}

std::vector<std::string> Workspace::remove_document(const std::string& doc_id) {
    auto it = docs_.find(doc_id);
    if (it == docs_.end()) return {};

    std::string pkg = it->second.package;
    for (const auto& shard : it->second.root_exports) {
        for (const auto& key : shard.symbol_keys) {
            auto sit = symbols_.find(key);
            if (sit != symbols_.end() && sit->second.doc_id == doc_id) {
                unindex_symbol_name(key);
                symbols_.erase(sit);
            }
        }
    }
    if (!pkg.empty()) {
        if (auto pit = pkg_to_docs_.find(pkg); pit != pkg_to_docs_.end()) {
            pit->second.erase(doc_id);
            if (pit->second.empty()) pkg_to_docs_.erase(pit);
        }
    }
    for (const auto& upkg : it->second.using_pkgs) {
        if (auto iit = pkg_importers_.find(upkg); iit != pkg_importers_.end()) {
            iit->second.erase(doc_id);
            if (iit->second.empty()) pkg_importers_.erase(iit);
        }
    }
    docs_.erase(it);
    ++generation_;

    if (pkg.empty()) return {};
    return collect_transitive_dependents_for_pkgs({pkg}, doc_id);
}

std::vector<std::string> Workspace::direct_dependents(std::string_view doc_id) const {
    auto it = docs_.find(std::string(doc_id));
    if (it == docs_.end() || it->second.package.empty()) return {};
    auto iit = pkg_importers_.find(it->second.package);
    if (iit == pkg_importers_.end()) return {};
    std::vector<std::string> out;
    for (const auto& dep : iit->second) {
        if (dep != doc_id) out.push_back(dep);
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<std::string> Workspace::transitive_dependents(std::string_view doc_id) const {
    auto it = docs_.find(std::string(doc_id));
    if (it == docs_.end() || it->second.package.empty()) return {};
    return collect_transitive_dependents_for_pkgs({it->second.package}, doc_id);
}

WorkspaceSnapshot Workspace::snapshot() const {
    WorkspaceSnapshot snap;
    snap.docs.reserve(docs_.size());
    for (const auto& [id, rec] : docs_) {
        snap.docs.push_back({id, rec.package, rec.using_pkgs, rec.model_hash, rec.export_hash, rec.metadata});
    }
    snap.symbols.reserve(symbols_.size());
    for (const auto& [_, sym] : symbols_) {
        snap.symbols.push_back({sym.doc_id, sym.package, sym.canonical_path, sym.type_name, sym.value});
    }
    std::sort(snap.docs.begin(), snap.docs.end(),
              [](const auto& a, const auto& b) { return a.doc_id < b.doc_id; });
    std::sort(snap.symbols.begin(), snap.symbols.end(), [](const auto& a, const auto& b) {
        if (a.doc_id != b.doc_id) return a.doc_id < b.doc_id;
        return a.canonical_path < b.canonical_path;
    });
    return snap;
}

void Workspace::restore(const WorkspaceSnapshot& snap) {
    symbols_.clear();
    name_index_.clear();
    docs_.clear();
    pkg_to_docs_.clear();
    pkg_importers_.clear();
    ++generation_;

    for (const auto& d : snap.docs) {
        DocRecord rec;
        rec.doc_id = d.doc_id;
        rec.package = d.package;
        rec.using_pkgs = d.using_pkgs;
        rec.model_hash = d.model_hash;
        rec.export_hash = d.export_hash;
        rec.metadata = d.metadata;
        if (rec.metadata) {
            for (u32 id : rec.metadata->metadata_decls) {
                ++rec.metadata_counts[rec.metadata->format_ref(rec.metadata->entries[id].head)];
            }
        }
        docs_.emplace(d.doc_id, std::move(rec));
        if (!d.package.empty()) pkg_to_docs_[d.package].insert(d.doc_id);
        for (const auto& u : d.using_pkgs) pkg_importers_[u].insert(d.doc_id);
    }

    for (const auto& s : snap.symbols) {
        ExportedSymbol sym;
        sym.doc_id = s.doc_id;
        sym.package = s.package;
        sym.canonical_path = s.canonical_path;
        sym.type_name = s.type_name;
        sym.value = s.value;
        symbols_[s.canonical_path] = sym;
        index_symbol_name(s.canonical_path);
        auto it = docs_.find(s.doc_id);
        if (it != docs_.end()) {
            if (it->second.root_exports.empty()) {
                RootExport shard;
                shard.path.clear();
                shard.root_hash = 0;
                it->second.root_exports.push_back(std::move(shard));
            }
            it->second.root_exports.front().symbol_keys.push_back(s.canonical_path);
        }
    }
}

u64 Workspace::document_model_hash(std::string_view doc_id) const {
    auto it = docs_.find(std::string(doc_id));
    return it == docs_.end() ? 0 : it->second.model_hash;
}

u64 Workspace::document_export_hash(std::string_view doc_id) const {
    auto it = docs_.find(std::string(doc_id));
    return it == docs_.end() ? 0 : it->second.export_hash;
}

std::vector<std::string> Workspace::known_packages() const {
    std::vector<std::string> out;
    out.reserve(pkg_to_docs_.size());
    for (const auto& [pkg, _] : pkg_to_docs_) {
        out.push_back(pkg);
    }
    std::sort(out.begin(), out.end());
    return out;
}

const Workspace::DocRecord* Workspace::metadata_owner(std::string_view absolute_path) const {
    if (!absolute_path.starts_with('/')) return nullptr;
    const auto name = short_name_of(absolute_path);
    if (name.empty() || (name.front() >= '0' && name.front() <= '9')) return nullptr;
    const auto pkg = pkg_to_docs_.find(std::string(absolute_path.substr(0, absolute_path.rfind('/'))));
    if (pkg == pkg_to_docs_.end()) return nullptr;
    const DocRecord* match = nullptr;
    const std::string key(name);
    for (const auto& doc_id : pkg->second) {
        const auto& record = docs_.at(doc_id);
        const auto it = record.metadata_counts.find(key);
        if (it == record.metadata_counts.end()) continue;
        if (match || it->second != 1) return nullptr;
        match = &record;
    }
    return match;
}

const Model* Workspace::find_metadata(std::string_view absolute_path) const {
    const auto* owner = metadata_owner(absolute_path);
    return owner ? owner->metadata.get() : nullptr;
}

std::string Workspace::metadata_document(std::string_view absolute_path) const {
    const auto* owner = metadata_owner(absolute_path);
    return owner ? owner->doc_id : std::string();
}

const Workspace::ExportedSymbol* Workspace::find(std::string_view canonical_path) const {
    auto it = symbols_.find(std::string(canonical_path));
    return it == symbols_.end() ? nullptr : &it->second;
}

const Workspace::ExportedSymbol* Workspace::find_via_usings(
    const std::vector<std::string>& using_pkgs,
    std::string_view short_name) const {
    for (const auto& upkg : using_pkgs) {
        std::string cand = join_pkg_path(upkg, std::string(short_name));
        if (const auto* s = find(cand)) return s;
    }
    return nullptr;
}

void Workspace::index_symbol_name(const std::string& canonical_path) {
    std::string_view sn = short_name_of(canonical_path);
    if (sn.empty() || sn[0] == '#') return;
    name_index_[std::string(sn)].insert(canonical_path);
}

void Workspace::unindex_symbol_name(const std::string& canonical_path) {
    std::string_view sn = short_name_of(canonical_path);
    if (sn.empty() || sn[0] == '#') return;
    auto it = name_index_.find(std::string(sn));
    if (it == name_index_.end()) return;
    it->second.erase(canonical_path);
    if (it->second.empty()) name_index_.erase(it);
}

std::vector<const Workspace::ExportedSymbol*> Workspace::find_by_name(std::string_view short_name) const {
    std::vector<const ExportedSymbol*> out;
    auto it = name_index_.find(std::string(short_name));
    if (it == name_index_.end()) return out;
    out.reserve(it->second.size());
    for (const auto& cpath : it->second) {
        if (const auto* s = find(cpath)) out.push_back(s);
    }
    std::sort(out.begin(), out.end(), [](const ExportedSymbol* a, const ExportedSymbol* b) {
        return a->canonical_path < b->canonical_path;
    });
    return out;
}

std::vector<const Workspace::ExportedSymbol*> Workspace::search_symbols(std::string_view query,
                                                                        size_t limit) const {
    std::vector<const ExportedSymbol*> out;
    if (limit == 0) return out;
    // Fast path: exact match first
    if (!query.empty()) {
        if (auto it = name_index_.find(std::string(query)); it != name_index_.end()) {
            for (const auto& cpath : it->second) {
                if (const auto* s = find(cpath)) out.push_back(s);
            }
        }
    }
    for (const auto& [name, paths] : name_index_) {
        if (!query.empty() && name == query) continue;
        if (query.empty() || icase_contains(name, query)) {
            for (const auto& cpath : paths) {
                if (const auto* s = find(cpath)) out.push_back(s);
            }
        } else {
            for (const auto& cpath : paths) {
                if (icase_contains(cpath, query)) {
                    if (const auto* s = find(cpath)) out.push_back(s);
                }
            }
        }
    }
    std::sort(out.begin(), out.end(), [&](const ExportedSymbol* a, const ExportedSymbol* b) {
        // Exact short-name match ranks first, then deterministic canonical path order
        bool a_exact = !query.empty() && short_name_of(a->canonical_path) == query;
        bool b_exact = !query.empty() && short_name_of(b->canonical_path) == query;
        if (a_exact != b_exact) return a_exact;
        return a->canonical_path < b->canonical_path;
    });
    if (out.size() > limit) out.resize(limit);
    return out;
}

// ---------------------------------------------------------------------------
// L3 Analyzer
// ---------------------------------------------------------------------------

namespace {

class Analyzer {
public:
    Analyzer(const Model& m, const profile::ProfileIndex& prof,
             const EvalContext& ctx, const Workspace* ws,
             const ValidationRegistry* validators,
             SemaEntryCache* entry_cache = nullptr,
             const std::vector<u64>* precomputed_root_hashes = nullptr)
        : m_(m), prof_(prof), ctx_(ctx), ws_(ws), validators_(validators),
          cache_(entry_cache), precomputed_root_hashes_(precomputed_root_hashes) {
        pkg_ = (m_.package_ref != kNullId) ? m_.format_ref(m_.package_ref) : std::string();
        for (const auto& u : m_.usings) {
            using_pkgs_.push_back(m_.format_ref(u.ref));
        }
    }

    static u64 compute_eval_ctx_hash(const EvalContext& ctx) {
        if (ctx.vars.empty()) return 0;
        std::vector<std::string> rows;
        rows.reserve(ctx.vars.size());
        for (const auto& [k, v] : ctx.vars) {
            rows.push_back(k + "=" + std::to_string(static_cast<int>(v.kind)) + ":" + v.to_string());
        }
        std::sort(rows.begin(), rows.end());
        std::string joined;
        for (const auto& r : rows) {
            joined += r;
            joined.push_back('\n');
        }
        return xxh3_64(joined.data(), joined.size());
    }

    SemaResult run() {
        res_.graph.nodes.reserve(m_.entries.size() + 1);
        res_.graph.path_to_node.reserve(m_.entries.size() * 2 + 1);
        res_.graph.entry_to_node.assign(m_.entries.size(), 0);
        node_to_root_idx_.reserve(m_.entries.size() + 1);
        node_to_root_idx_.push_back(UINT32_MAX);  // sentinel node 0

        res_.graph.package = pkg_;

        // Pass 1: Build scope tree & canonical addresses for every Entry
        scopes_.reserve(m_.entries.size() + 1);
        scopes_.emplace_back();
        children_.reserve(m_.entries.size());
        build_scope_tree(0, pkg_, m_.root_entries);
        check_metadata_declarations();

        // Pass 1b: Check frame decorators (target = .frame)
        check_frame_decorators();

        // Fast uncached path when no SemaEntryCache is supplied
        if (!cache_) {
            for (u32 nid = 1; nid < res_.graph.nodes.size(); ++nid) {
                std::unordered_set<std::string> visiting;
                materialize_overlay(nid, visiting);
            }
            for (u32 nid = 1; nid < res_.graph.nodes.size(); ++nid) {
                check_node(nid);
            }
            for (u32 nid = 1; nid < res_.graph.nodes.size(); ++nid) {
                eval_node(nid);
            }
            for (u32 nid = 1; nid < res_.graph.nodes.size(); ++nid) {
                build_edges(nid);
            }
            finish_global_checks();
            return std::move(res_);
        }

        // Incremental Entry-level Sema Cache path
        const u64 prof_gen = prof_.generation();
        const u64 ws_gen = ws_ ? ws_->generation() : 0;
        const u64 ctx_hash = compute_eval_ctx_hash(ctx_);
        const u64 metadata_hash = hash_metadata(m_);
        const bool env_changed = (cache_->profile_gen != prof_gen ||
                                  cache_->metadata_hash != metadata_hash ||
                                  cache_->eval_ctx_hash != ctx_hash ||
                                  cache_->package_path != pkg_ ||
                                  cache_->using_pkgs != using_pkgs_);
        const bool workspace_changed = (cache_->workspace_gen != ws_gen);
        if (env_changed) {
            cache_->clear();
            cache_->profile_gen = prof_gen;
            cache_->workspace_gen = ws_gen;
            cache_->eval_ctx_hash = ctx_hash;
            cache_->metadata_hash = metadata_hash;
            cache_->package_path = pkg_;
            cache_->using_pkgs = using_pkgs_;
        } else {
            // Do not clear local-only roots when only the workspace changes.
            cache_->workspace_gen = ws_gen;
        }

        const size_t num_roots = root_paths_.size();
        std::vector<u64> root_hashes(num_roots, 0);
        if (precomputed_root_hashes_ && precomputed_root_hashes_->size() == num_roots) {
            root_hashes = *precomputed_root_hashes_;
        } else {
            for (size_t i = 0; i < num_roots; ++i) {
                root_hashes[i] = hash_entry(m_, m_.root_entries[i]);
            }
        }

        // 1. Identify directly changed, added, or removed roots
        std::unordered_set<std::string> cur_root_set(root_paths_.begin(), root_paths_.end());
        std::unordered_set<std::string> dirty_paths;
        bool root_set_changed = (cur_root_set.size() != cache_->shards.size());
        for (const auto& [old_path, _] : cache_->shards) {
            if (cur_root_set.find(old_path) == cur_root_set.end()) {
                dirty_paths.insert(old_path);
                root_set_changed = true;
            }
        }
        for (size_t i = 0; i < num_roots; ++i) {
            auto it = cache_->shards.find(root_paths_[i]);
            if (it == cache_->shards.end()) {
                dirty_paths.insert(root_paths_[i]);
                root_set_changed = true;
            } else if (it->second.root_hash != root_hashes[i]) {
                dirty_paths.insert(root_paths_[i]);
            }
        }

        if (workspace_changed) {
            for (const auto& [rpath, shard] : cache_->shards) {
                if (shard.has_workspace_ref) dirty_paths.insert(rpath);
            }
        }

        // 2. Reverse dependency closure over cached shards
        std::unordered_map<std::string, std::vector<std::string>> rev_deps;
        for (const auto& [rpath, shard] : cache_->shards) {
            if (root_set_changed && shard.has_unresolved_ref) {
                dirty_paths.insert(rpath);
            }
            for (const auto& dep : shard.dep_root_paths) {
                rev_deps[dep].push_back(rpath);
            }
        }
        std::queue<std::string> bfs;
        for (const auto& dp : dirty_paths) bfs.push(dp);
        while (!bfs.empty()) {
            std::string cur = std::move(bfs.front());
            bfs.pop();
            auto rit = rev_deps.find(cur);
            if (rit == rev_deps.end()) continue;
            for (const auto& dependent : rit->second) {
                if (dirty_paths.insert(dependent).second) {
                    bfs.push(dependent);
                }
            }
        }

        // Remove stale shards for deleted roots
        for (auto it = cache_->shards.begin(); it != cache_->shards.end();) {
            if (cur_root_set.find(it->first) == cur_root_set.end()) {
                it = cache_->shards.erase(it);
            } else {
                ++it;
            }
        }

        // 3. Replay clean cached shards into res_ (so dirty roots can read their evaluated/materialized values in O(1))
        std::vector<bool> root_is_dirty(num_roots, false);
        u64 cached_cnt = 0;
        u64 recomputed_cnt = 0;
        for (size_t i = 0; i < num_roots; ++i) {
            if (dirty_paths.find(root_paths_[i]) != dirty_paths.end()) {
                root_is_dirty[i] = true;
                ++recomputed_cnt;
                continue;
            }
            ++cached_cnt;
            const auto& shard = cache_->shards.at(root_paths_[i]);
            for (const auto& [k, v] : shard.materialized_fields) {
                res_.materialized_fields.emplace(k, v);
            }
            for (const auto& [k, v] : shard.evaluated) {
                res_.evaluated.emplace(k, v);
            }
            for (const auto& [k, v] : shard.resolved_targets) {
                res_.resolved_targets.emplace(k, v);
            }
            for (const auto& [k, v] : shard.merged_decorators) {
                res_.merged_decorators.emplace(k, v);
            }
        }

        // 4. Recompute ONLY dirty roots, tracking per-root dependencies & outputs
        const size_t frame_diags_end = res_.diags.size();
        root_deps_.assign(num_roots, {});
        root_has_unresolved_.assign(num_roots, false);
        root_has_workspace_ref_.assign(num_roots, false);

        auto is_node_dirty = [&](u32 nid) -> bool {
            u32 ridx = node_to_root_idx_[nid];
            return ridx < num_roots && root_is_dirty[ridx];
        };

        for (u32 nid = 1; nid < res_.graph.nodes.size(); ++nid) {
            if (!is_node_dirty(nid)) continue;
            std::unordered_set<std::string> visiting;
            materialize_overlay(nid, visiting);
        }
        for (u32 nid = 1; nid < res_.graph.nodes.size(); ++nid) {
            if (!is_node_dirty(nid)) continue;
            check_node(nid);
        }
        for (u32 nid = 1; nid < res_.graph.nodes.size(); ++nid) {
            if (!is_node_dirty(nid)) continue;
            eval_node(nid);
        }
        for (u32 nid = 1; nid < res_.graph.nodes.size(); ++nid) {
            if (!is_node_dirty(nid)) continue;
            build_edges(nid);
        }

        // 5. Partition freshly computed dirty outputs into per-root shards
        std::vector<SemaEntryCache::RootShard> fresh_shards(num_roots);
        for (size_t i = 0; i < num_roots; ++i) {
            if (!root_is_dirty[i]) continue;
            fresh_shards[i].root_path = root_paths_[i];
            fresh_shards[i].root_hash = root_hashes[i];
            fresh_shards[i].dep_root_paths = std::move(root_deps_[i]);
            fresh_shards[i].has_unresolved_ref = root_has_unresolved_[i];
            fresh_shards[i].has_workspace_ref = root_has_workspace_ref_[i];
        }

        auto root_idx_for_path = [&](std::string_view p) -> u32 {
            if (size_t at = p.find('@'); at != std::string_view::npos) p = p.substr(0, at);
            u32 nid = 0;
            if (res_.graph.lookup(p, nid)) return node_to_root_idx_[nid];
            return UINT32_MAX;
        };

        std::vector<SemaDiag> frame_diags(res_.diags.begin(),
                                          res_.diags.begin() + static_cast<std::ptrdiff_t>(frame_diags_end));
        std::vector<SemaDiag> orphan_diags;
        for (size_t i = frame_diags_end; i < res_.diags.size(); ++i) {
            u32 ridx = root_idx_for_path(res_.diags[i].path);
            if (ridx < num_roots && root_is_dirty[ridx]) {
                fresh_shards[ridx].diags.push_back(std::move(res_.diags[i]));
            } else {
                orphan_diags.push_back(std::move(res_.diags[i]));
            }
        }
        for (const auto& [k, v] : res_.materialized_fields) {
            u32 ridx = root_idx_for_path(k);
            if (ridx < num_roots && root_is_dirty[ridx]) fresh_shards[ridx].materialized_fields.emplace_back(k, v);
        }
        for (const auto& [k, v] : res_.evaluated) {
            u32 ridx = root_idx_for_path(k);
            if (ridx < num_roots && root_is_dirty[ridx]) fresh_shards[ridx].evaluated.emplace_back(k, v);
        }
        for (const auto& [k, v] : res_.resolved_targets) {
            u32 ridx = root_idx_for_path(k);
            if (ridx < num_roots && root_is_dirty[ridx]) fresh_shards[ridx].resolved_targets.emplace_back(k, v);
        }
        for (const auto& [k, v] : res_.merged_decorators) {
            u32 ridx = root_idx_for_path(k);
            if (ridx < num_roots && root_is_dirty[ridx]) fresh_shards[ridx].merged_decorators.emplace_back(k, v);
        }
        for (const auto& ge : res_.graph.edges) {
            if (ge.from_node == 0 || ge.from_node >= node_to_root_idx_.size()) continue;
            u32 ridx = node_to_root_idx_[ge.from_node];
            if (ridx < num_roots && root_is_dirty[ridx]) {
                fresh_shards[ridx].edges.push_back(SemaEntryCache::CachedEdge{
                    res_.graph.nodes[ge.from_node].canonical_path,
                    ge.to_path,
                    ge.kind,
                    ge.to_node != 0});
            }
        }
        for (size_t i = 0; i < num_roots; ++i) {
            if (root_is_dirty[i]) {
                cache_->shards[root_paths_[i]] = std::move(fresh_shards[i]);
            }
        }

        // 6. Assemble deterministic final diags & edges across all roots (clean + dirty)
        res_.diags = std::move(frame_diags);
        res_.graph.edges.clear();
        for (size_t i = 0; i < num_roots; ++i) {
            const auto& shard = cache_->shards.at(root_paths_[i]);
            for (const auto& d : shard.diags) res_.diags.push_back(d);
            for (const auto& ce : shard.edges) {
                u32 from_nid = 0;
                if (!res_.graph.lookup(ce.from_path, from_nid)) continue;
                u32 to_nid = 0;
                if (ce.target_is_local) (void)res_.graph.lookup(ce.to_path, to_nid);
                res_.graph.edges.push_back(GraphEdge{from_nid, to_nid, ce.to_path, ce.kind});
            }
        }
        for (auto& od : orphan_diags) res_.diags.push_back(std::move(od));

        cache_->last_cached_roots = cached_cnt;
        cache_->last_recomputed_roots = recomputed_cnt;
        cache_->total_cached_roots += cached_cnt;
        cache_->total_recomputed_roots += recomputed_cnt;

        finish_global_checks();
        return std::move(res_);
    }

private:
    void finish_global_checks() {
        for (const auto& cyc : res_.graph.detect_cycles()) {
            res_.diags.push_back({"E0401", "", "relationship cycle detected: " + cyc});
        }
        if (validators_) {
            ValidationContext vctx{m_, prof_, ws_, res_};
            for (const auto& rule : validators_->rules()) {
                rule->validate(vctx);
            }
        }
    }

    void note_dep(u32 from_node, u32 to_node) const {
        if (!cache_ || root_deps_.empty()) return;
        if (from_node == 0 || from_node >= node_to_root_idx_.size()) return;
        u32 from_r = node_to_root_idx_[from_node];
        if (from_r >= root_deps_.size()) return;
        if (to_node == 0 || to_node >= node_to_root_idx_.size()) {
            root_has_unresolved_[from_r] = true;
            return;
        }
        u32 to_r = node_to_root_idx_[to_node];
        if (to_r < root_paths_.size() && to_r != from_r) {
            root_deps_[from_r].insert(root_paths_[to_r]);
        }
    }
    void note_workspace_dep(u32 from_node) const {
        if (!cache_ || root_has_workspace_ref_.empty()) return;
        if (from_node == 0 || from_node >= node_to_root_idx_.size()) return;
        u32 ridx = node_to_root_idx_[from_node];
        if (ridx < root_has_workspace_ref_.size()) root_has_workspace_ref_[ridx] = true;
    }

    void build_scope_tree(u32 parent_node, std::string parent_path, std::span<const u32> eids) {
        const auto items = m_.scope_children(eids, res_.graph.nodes[parent_node].entry_id);
        size_t offset = children_.size();
        scopes_[parent_node] = {static_cast<u32>(offset), static_cast<u32>(items.size()),
                                !items.empty() && items.front().ordinal != kNoOrdinal};
        children_.resize(offset + items.size());
        for (const auto& item : items) {
            const u32 eid = item.entry_id;
            auto short_name = m_.scope_name(item);
            std::string cpath = join_pkg_path(parent_path, short_name);
            u32 nid = static_cast<u32>(res_.graph.nodes.size());
            u32 ridx = (parent_node == 0) ? static_cast<u32>(root_paths_.size())
                                          : node_to_root_idx_[parent_node];
            if (parent_node == 0) root_paths_.push_back(cpath);
            node_to_root_idx_.push_back(ridx);
            GraphNode gn;
            gn.id = nid;
            gn.entry_id = eid;
            gn.parent_node = parent_node;
            gn.type_name = declared_type_name(m_, m_.entries[eid]);
            // Index by the package-local key before moving the path into the
            // node: this drops two string copies per node AND keeps the key
            // short, since the package prefix is shared by every node.
            {
                const auto key = res_.graph.local_key(cpath);
                res_.graph.path_to_node.emplace(
                    std::string(key.value_or(std::string_view(cpath))), nid);
            }
            gn.name = std::move(short_name);
            gn.canonical_path = std::move(cpath);
            res_.graph.nodes.push_back(std::move(gn));
            if (eid < res_.graph.entry_to_node.size()) res_.graph.entry_to_node[eid] = nid;
            scopes_.emplace_back();
            children_[offset++] = nid;

            const auto children = m_.container_entries(m_.body_container_of(eid));
            if (!children.empty()) build_scope_tree(nid, res_.graph.nodes[nid].canonical_path, children);
        }
    }

    u32 find_child_by_name(u32 scope_node, std::string_view name) const {
        if (scope_node >= scopes_.size()) return 0;
        auto& scope = scopes_[scope_node];
        if (!scope.count) return 0;
        const auto kids = std::span<const u32>(children_).subspan(scope.offset, scope.count);
        if (scope.count <= 8) {
            for (u32 id : kids) if (res_.graph.nodes[id].name == name) return id;
            return 0;
        }
        if (!scope.names) {
            scope.names = std::make_unique<NameIndex>();
            scope.names->reserve(scope.count);
            for (u32 id : kids) scope.names->emplace(res_.graph.nodes[id].name, id);
        }
        const auto it = scope.names->find(name);
        return it == scope.names->end() ? 0 : it->second;
    }

    u32 walk_parts_from(u32 start_scope, const RefRec& r, u32 start_idx = 0) const {
        u32 cur = start_scope;
        for (u32 i = start_idx; i < r.parts_cnt; ++i) {
            const auto& p = m_.parts[m_.chld[r.parts_off + i]];
            if (p.ordinal != kNoOrdinal) {
                const auto& scope = scopes_.at(cur);
                if (!scope.list || p.ordinal >= scope.count) return 0;
                cur = children_[scope.offset + p.ordinal];
            } else {
                cur = find_child_by_name(cur, m_.format_part(p));
            }
            if (cur == 0) return 0;
        }
        return cur;
    }

    u32 resolve_ref_node(u32 from_node, u32 ref_id) const {
        u32 tgt = resolve_ref_node_impl(from_node, ref_id);
        note_dep(from_node, tgt);
        return tgt;
    }

    u32 resolve_ref_node_impl(u32 from_node, u32 ref_id) const {
        if (ref_id == kNullId) return 0;
        const auto& r = m_.refs[ref_id];
        u32 cur_scope = res_.graph.nodes[from_node].parent_node;

        if (r.scope == RefScope::Abs || r.scope == RefScope::RelSelf) {
            std::string rel;
            for (u32 i = 0; i < r.parts_cnt; ++i) {
                const auto& pt = m_.parts[m_.chld[r.parts_off + i]];
                if (!rel.empty()) rel.push_back('/');
                rel += m_.format_part(pt);
            }
            std::string full = (r.scope == RefScope::Abs)
                                   ? ("/" + rel)
                                   : join_pkg_path(pkg_, rel);
            u32 found = 0;
            if (res_.graph.lookup(full, found)) return found;
            return 0;
        }
        if (r.scope == RefScope::RelParent) {
            u32 target_scope = cur_scope;
            for (u32 k = 0; k < r.up_levels; ++k) {
                if (target_scope == 0) return 0;
                target_scope = res_.graph.nodes[target_scope].parent_node;
            }
            return walk_parts_from(target_scope, r);
        }
        if (r.scope == RefScope::Self) {
            return walk_parts_from(cur_scope, r);
        }
        if (r.scope == RefScope::Outer) {
            u32 scope = cur_scope;
            while (scope != 0) {
                scope = res_.graph.nodes[scope].parent_node;
                u32 hit = walk_parts_from(scope, r);
                if (hit != 0) return hit;
            }
            return 0;
        }
        u32 scope = cur_scope;
        while (true) {
            u32 hit = walk_parts_from(scope, r);
            if (hit != 0) return hit;
            if (scope == 0) break;
            scope = res_.graph.nodes[scope].parent_node;
        }
        return 0;
    }

    // Resolve against Workspace (absolute path or `using /pkg` short name)
    const Workspace::ExportedSymbol* resolve_ref_workspace(u32 ref_id) const {
        if (!ws_ || ref_id == kNullId) return nullptr;
        const auto& r = m_.refs[ref_id];
        if (r.scope != RefScope::Abs && r.scope != RefScope::None) return nullptr;

        // Build the candidate from the reference's SEGMENTS, not its source text.
        // A canonical path always separates segments with `/`, but a reference may
        // write them with `.` (`Box.Leaf`). Joining the raw text produced
        // `/lib/Box.Leaf`, which never matches `/lib/Box/Leaf`, so every
        // composite cross-document reference was reported as unresolved (E0201)
        // while WorkspaceResolver resolved it correctly.
        const std::vector<std::string> segs = LocalResolver::ref_segments(m_, ref_id);
        if (segs.empty()) return nullptr;
        std::string joined;
        for (size_t i = 0; i < segs.size(); ++i) {
            if (i) joined += "/";
            joined += segs[i];
        }
        if (r.scope == RefScope::Abs) return ws_->find("/" + joined);
        return ws_->find_via_usings(using_pkgs_, joined);
    }

    // Check target compatibility for a decorator Type
    void check_decorator_target(const profile::TypeDef& td, profile::TargetKind actual,
                                const std::string& host_path) {
        if (td.targets.empty()) return;
        if (std::find(td.targets.begin(), td.targets.end(), actual) == td.targets.end()) {
            // `entry` is a general fallback for `member`
            if (actual == profile::TargetKind::Member &&
                std::find(td.targets.begin(), td.targets.end(), profile::TargetKind::Entry) != td.targets.end()) {
                return;
            }
            res_.diags.push_back({"E0310", host_path,
                                   "decorator `#[" + td.name + "]` is not allowed on this target kind"});
        }
    }

    struct MetadataBlock {
        const Model* model = nullptr;
        const EntryRec* entry = nullptr;
        bool checking = false;
        bool checked = false;
        bool valid = false;
        bool external = false;
        u32 size = 0;
        u32 depth = 1;
    };
    using MetadataIndex = std::unordered_map<std::string, MetadataBlock>;
    std::unordered_map<const Model*, MetadataIndex> metadata_;
    static constexpr u32 max_metadata_depth = 128;
    static constexpr u32 max_metadata_items = 1u << 20;

    MetadataIndex& metadata_index(const Model& model) {
        auto [it, inserted] = metadata_.try_emplace(&model);
        auto& index = it->second;
        if (inserted) {
            for (const auto id : model.metadata_decls) {
                const auto& entry = model.entries[id];
                const auto name = model.format_ref(entry.head);
                if (!index.emplace(name, MetadataBlock{&model, &entry}).second) {
                    res_.diags.push_back({"E0202", "!" + name, "duplicate metadata declaration `!" + name + "`"});
                }
            }
        }
        return index;
    }

    MetadataBlock* metadata_target(const Model& origin, const std::string& ref, const std::string& host) {
        const auto name = short_name_of(ref);
        const Model* model = &origin;
        if (ref.starts_with('/')) {
            const bool numeric = !name.empty() && name.front() >= '0' && name.front() <= '9';
            if (numeric) model = nullptr;
            else if (ws_) model = ws_->find_metadata(ref);
            else if (ref.substr(0, ref.rfind('/')) == pkg_ && metadata_index(m_).contains(std::string(name))) model = &m_;
            else model = nullptr;
        } else if (name != ref) {
            model = nullptr;
        } else if (!metadata_index(origin).contains(std::string(name)) && ws_ && &origin == &m_ && !pkg_.empty()) {
            const bool numeric = !name.empty() && name.front() >= '0' && name.front() <= '9';
            if (!numeric) model = ws_->find_metadata(pkg_ + "/" + ref);
        }
        if (model) {
            auto& index = metadata_index(*model);
            if (auto it = index.find(std::string(name)); it != index.end()) return &it->second;
        }
        res_.diags.push_back({"E0201", host, "unresolved metadata reference `!" + ref + "`"});
        return nullptr;
    }

    bool check_block(MetadataBlock& block, const std::string& path, u32 depth, bool* caller_depth_hit = nullptr) {
        if (block.checked) return block.valid;
        if (block.checking || depth > max_metadata_depth) {
            if (!block.checking && caller_depth_hit) *caller_depth_hit = true;
            res_.diags.push_back({"E0401", path, block.checking ? "metadata reference cycle" : "metadata nesting limit exceeded"});
            return false;
        }
        block.checking = true;
        const auto& model = *block.model;
        const auto& entry = *block.entry;
        bool valid = true;
        bool depth_hit = false;
        for (u32 i = 0; i < entry.mounts_cnt; ++i) {
            const auto& mr = model.mounts[model.chld[entry.mounts_off + i]];
            if (mr.is_ref) {
                const auto ref = model.format_ref(mr.path);
                auto* next = metadata_target(model, ref, path);
                block.external |= ref.starts_with('/');
                if (!next) { valid = false; continue; }
                bool child_depth_hit = false;
                const bool child_valid = check_block(*next, "!" + ref, depth + 1, &child_depth_hit);
                if (child_depth_hit) depth_hit = true;
                block.external |= next->external;
                if (!child_valid) { valid = false; continue; }
                block.size += next->size + 1;
                block.depth = std::max(block.depth, next->depth + 1);
            } else {
                if (mr.path && !prof_.find_type(model.format_ref(mr.path))) {
                    res_.diags.push_back({"E0305", path, "undeclared decorator Type `#[" + model.format_ref(mr.path) + "]`"});
                    valid = false;
                }
                ++block.size;
            }
            if (block.size > max_metadata_items || block.depth > max_metadata_depth) {
                res_.diags.push_back({"E0401", path, "metadata expansion limit exceeded"});
                valid = false;
                break;
            }
        }
        block.checking = false;
        if (depth_hit) {
            if (caller_depth_hit) *caller_depth_hit = true;
            block.size = 0;
            block.depth = 0;
            return false;
        }
        block.checked = true;
        block.valid = valid;
        return valid;
    }

    void check_metadata_declarations() {
        if (m_.metadata_decls.empty()) return;
        auto& index = metadata_index(m_);
        for (auto id : m_.metadata_decls) {
            const auto name = m_.format_ref(m_.entries[id].head);
            check_block(index.at(name), "!" + name, 1);
        }
    }

    void check_frame_decorators() {
        if (m_.package_ref != kNullId) {
            check_mounts(m_.package_mounts_off, m_.package_mounts_cnt, pkg_, profile::TargetKind::Frame, 0);
        }
        for (const auto& u : m_.usings) {
            check_mounts(u.mounts_off, u.mounts_cnt, m_.format_ref(u.ref), profile::TargetKind::Frame, 0);
        }
    }

    // Pass 2a: Value-level Overlay materialization (`resolve(D) = D + resolve(Base)`)
    const std::unordered_map<std::string, std::string>* materialize_overlay(
        u32 nid, std::unordered_set<std::string>& visiting) {
        const auto& gn = res_.graph.nodes[nid];
        if (auto it = res_.materialized_fields.find(gn.canonical_path);
            it != res_.materialized_fields.end()) {
            return &it->second;
        }
        const auto& e = m_.entries[gn.entry_id];
        u32 blk = m_.body_container_of(e);
        if (blk == kNullId) return nullptr;

        // Collect own direct `name = val` / `name : T = val` fields & detect `base = Ref`
        std::string base_field_name = "base";
        profile::MergePolicy policy = profile::MergePolicy::Deep;
        const std::string* best_ov_key = nullptr;
        for (const auto& [k, ov] : prof_.overlays) {
            if (!best_ov_key || k < *best_ov_key) {
                best_ov_key = &k;
                base_field_name = ov.base_field;
                policy = ov.merge;
            }
        }

        std::unordered_map<std::string, std::string> own;
        u32 base_ref_id = kNullId;
        const auto& c = m_.containers[blk];
        for (u32 i = 0; i < c.entries_cnt; ++i) {
            const auto& me = m_.entries[m_.chld[c.entries_off + i]];
            if (me.head == kNullId) continue;
            std::string fname = m_.format_ref(me.head);
            u32 fvid = m_.value_of_entry(me);
            if (fname == base_field_name && fvid != kNullId && m_.values[fvid].kind == ValueKind::Ref) {
                base_ref_id = static_cast<u32>(m_.values[fvid].payload);
                continue;
            }
            own[fname] = value_repr(m_, fvid);
        }

        if (base_ref_id == kNullId) return nullptr;

        if (!visiting.insert(gn.canonical_path).second) {
            res_.diags.push_back({"E0307", gn.canonical_path,
                                  "Overlay base cycle detected at `" + gn.canonical_path + "`"});
            return nullptr;
        }

        std::unordered_map<std::string, std::string> merged;
        u32 base_nid = resolve_ref_node(nid, base_ref_id);
        if (base_nid != 0) {
            if (const auto* parent_mat = materialize_overlay(base_nid, visiting)) {
                merged = *parent_mat;
            } else {
                // Base has no further base; read its direct fields
                u32 bblk = m_.body_container_of(m_.entries[res_.graph.nodes[base_nid].entry_id]);
                if (bblk != kNullId) {
                    const auto& bc = m_.containers[bblk];
                    for (u32 i = 0; i < bc.entries_cnt; ++i) {
                        const auto& be = m_.entries[m_.chld[bc.entries_off + i]];
                        if (be.head != kNullId) {
                            merged[m_.format_ref(be.head)] = value_repr(m_, m_.value_of_entry(be));
                        }
                    }
                }
            }
        } else {
            res_.diags.push_back({"E0201", gn.canonical_path,
                                  "unresolved Overlay base `" + m_.format_ref(base_ref_id) + "`"});
        }

        if (policy == profile::MergePolicy::Replace) {
            merged = own;
        } else {
            for (const auto& [k, v] : own) merged[k] = v;
        }

        visiting.erase(gn.canonical_path);
        auto [ins, _] = res_.materialized_fields.emplace(gn.canonical_path, std::move(merged));
        return &ins->second;
    }

    void check_mounts(u32 off, u32 count, const std::string& path, profile::TargetKind target, u32 nid) {
        if (!count) return;
        std::unordered_set<std::string> seen;
        u32 budget = max_metadata_items;
        auto visit = [&](auto&& self, const Model& model, u32 first, u32 size, bool direct) -> void {
            for (u32 i = 0; i < size; ++i) {
                const auto& mr = model.mounts[model.chld[first + i]];
                if (mr.is_ref) {
                    const auto ref = model.format_ref(mr.path);
                    if (ref.starts_with('/')) note_workspace_dep(nid);
                    auto* block = metadata_target(model, ref, path);
                    if (!block) continue;
                    const bool valid = check_block(*block, "!" + ref, 1);
                    if (block->external) note_workspace_dep(nid);
                    if (!valid) {
                        if (direct && ref.starts_with('/')) {
                            res_.diags.push_back({"E0201", path, "invalid external metadata `!" + ref + "`"});
                        }
                        continue;
                    }
                    if (direct) {
                        if (block->size >= budget) {
                            res_.diags.push_back({"E0401", path, "metadata expansion limit exceeded"});
                            return;
                        }
                        budget -= block->size + 1;
                        res_.resolved_targets[path + "@!" + ref] = "!" + ref;
                    }
                    self(self, *block->model, block->entry->mounts_off, block->entry->mounts_cnt, false);
                    continue;
                }
                if (direct) {
                    if (!budget) {
                        res_.diags.push_back({"E0401", path, "metadata expansion limit exceeded"});
                        return;
                    }
                    --budget;
                }
                const auto name = mr.path ? model.format_ref(mr.path) : std::string();
                const auto* td = mr.path ? prof_.find_type(name) : nullptr;
                if (mr.path && !td) {
                    res_.diags.push_back({"E0305", path, "undeclared decorator Type `#[" + name + "]`"});
                    continue;
                }
                if (td) check_decorator_target(*td, target, path);
                const auto key = path + "@" + (td ? td->name : name);
                const auto merge = td ? td->merge : profile::MergePolicy::Deep;
                const bool repeated = !seen.emplace(key).second;
                if (repeated && merge == profile::MergePolicy::Conflict) {
                    res_.diags.push_back({"E0306", path, "conflicting duplicate decorator `#[" + name + "]` (merge = conflict)"});
                    continue;
                }
                auto& bag = res_.merged_decorators[key];
                if (!repeated || merge == profile::MergePolicy::Replace) bag.clear();
                if (mr.payload_kind != MountPayloadKind::Container) continue;
                for (u32 id : model.container_entries(mr.payload)) {
                    const auto& field = model.entries[id];
                    if (!field.head) continue;
                    const auto field_name = model.format_ref(field.head);
                    auto value = value_repr(model, model.value_of_entry(field));
                    if (repeated && merge == profile::MergePolicy::Shallow && bag.contains(field_name) && bag[field_name] != value) {
                        res_.diags.push_back({"E0306", path, "decorator `#[" + name + "]` field conflict on `" + field_name + "`"});
                    } else bag[field_name] = std::move(value);
                }
            }
        };
        visit(visit, m_, off, count, true);
    }

    void check_node(u32 nid) {
        const auto& gn = res_.graph.nodes[nid];
        const auto& e = m_.entries[gn.entry_id];
        const auto actual_target = (gn.type_name == "Type" || gn.type_name == "/vsl/meta/Type")
                ? profile::TargetKind::Type
                : (gn.parent_node != 0 ? profile::TargetKind::Member : profile::TargetKind::Entry);
        check_mounts(e.mounts_off, e.mounts_cnt, gn.canonical_path, actual_target, nid);

        // 2b. Parent Domain connective whitelist (E0303)
        if (gn.parent_node != 0 && e.tail != kNullId) {
            const auto& parent_gn = res_.graph.nodes[gn.parent_node];
            if (!parent_gn.type_name.empty()) {
                if (const auto* ptd = prof_.find_type(parent_gn.type_name); ptd && !ptd->domain.empty()) {
                    if (const auto* dom = prof_.find_domain(ptd->domain)) {
                        auto conn = tail_to_connective(m_.tails[e.tail].kind);
                        if (std::find(dom->allows.begin(), dom->allows.end(), conn) == dom->allows.end()) {
                            res_.diags.push_back({"E0303", gn.canonical_path,
                                                  "connective not allowed in domain `" + dom->name + "`"});
                        }
                    }
                }
            }
        }

        // 2c. Fixed-length sequence type `[T][N]` check (E0313)
        if (e.tail != kNullId && m_.tails[e.tail].kind == TailKind::Typed) {
            u32 tid = m_.tails[e.tail].a;
            if (tid != kNullId && m_.types[tid].kind == TypeKind::Seq && m_.types[tid].b != 0) {
                u32 expected_len = m_.types[tid].b;
                u32 vid = m_.value_of_entry(e);
                if (vid != kNullId && m_.values[vid].kind == ValueKind::Container) {
                    u32 actual_len = m_.containers[static_cast<u32>(m_.values[vid].payload)].entries_cnt;
                    if (actual_len != expected_len) {
                        res_.diags.push_back({"E0313", gn.canonical_path,
                                              "sequence length " + std::to_string(actual_len) +
                                                  " does not match declared [" + std::to_string(expected_len) + "]"});
                    }
                }
            }
        }

        // 2d. Record required & unknown field checks (E0311 / E0312)
        if (!gn.type_name.empty()) {
            const auto* td = prof_.find_type(gn.type_name);
            u32 blk = m_.body_container_of(e);
            if (td && td->kind == profile::TypeKind::Record && blk != kNullId) {
                const auto& expected_fields = prof_.resolve_fields(td->qname);
                if (expected_fields.empty()) return;
                // The allowed-name set depends only on the Type, so build it once
                // per type per analysis instead of once per node. This is a pure
                // per-analyze memo: a cold Analyzer simply rebuilds it.
                const std::unordered_set<std::string>& known_names =
                    known_names_for(td->qname, expected_fields);

                // Enumerate the fields actually written, without materialising a
                // set. Profiling showed allocation and string-keyed hash inserts
                // dominate this path; field counts are small, so iterating the
                // source and scanning linearly is cheaper than building a set.
                auto for_each_present = [&](auto&& fn) {
                    if (auto mit = res_.materialized_fields.find(gn.canonical_path);
                        mit != res_.materialized_fields.end()) {
                        for (const auto& [k, _] : mit->second) fn(std::string_view(k));
                        return;
                    }
                    const auto& c = m_.containers[blk];
                    for (u32 i = 0; i < c.entries_cnt; ++i) {
                        const auto& me = m_.entries[m_.chld[c.entries_off + i]];
                        if (me.head == kNullId) continue;
                        if (auto nm = m_.ref_simple_name(me.head)) {
                            fn(*nm);
                        } else {
                            // Rare composite reference: compose into a reused
                            // buffer; the view is valid for the duration of fn.
                            owned_ref_scratch_ = m_.format_ref(me.head);
                            fn(std::string_view(owned_ref_scratch_));
                        }
                    }
                };

                for (const auto& f : expected_fields) {
                    if (!f.required) continue;
                    bool found = false;
                    for_each_present([&](std::string_view n) {
                        if (n == f.name) found = true;
                    });
                    if (!found) {
                        res_.diags.push_back({"E0311", gn.canonical_path,
                                              "missing required field `" + f.name + "` for Type `" + td->name + "`"});
                    }
                }
                if (!td->open) {
                    for_each_present([&](std::string_view pname) {
                        if (known_names.find(std::string(pname)) == known_names.end()) {
                            res_.diags.push_back({"E0312", gn.canonical_path,
                                                  "unknown field `" + std::string(pname) + "` on closed Type `" + td->name + "`"});
                        }
                    });
                }
            }
        }

        // 2e. Scalar type check + single-codepoint string coercion (VSL-D050) + Ref resolution
        u32 vid = m_.value_of_entry(e);
        if (!gn.type_name.empty() && vid != kNullId) {
            const auto& vr = m_.values[vid];
            if (vr.kind == ValueKind::Ref) {
                u32 rid = static_cast<u32>(vr.payload);
                u32 tgt = resolve_ref_node(nid, rid);
                if (tgt != 0) {
                    res_.resolved_targets[gn.canonical_path] = res_.graph.nodes[tgt].canonical_path;
                } else {
                    note_workspace_dep(nid);
                    if (const auto* wsym = resolve_ref_workspace(rid)) {
                        res_.resolved_targets[gn.canonical_path] = wsym->canonical_path;
                    } else {
                    const auto* td = prof_.find_type(gn.type_name);
                    const auto& rr = m_.refs[rid];
                    if (td && td->kind == profile::TypeKind::Enum && rr.scope == RefScope::Self && rr.parts_cnt == 1) {
                        std::string ev = std::string(m_.str(m_.parts[m_.chld[rr.parts_off]].name));
                        if (std::find(td->enum_values.begin(), td->enum_values.end(), ev) == td->enum_values.end()) {
                            res_.diags.push_back({"E0302", gn.canonical_path,
                                                  "unknown enum value `." + ev + "` for Type `" + td->name + "`"});
                        }
                    }
                    }
                }
            }
            if (prof_.is_integer_scalar(gn.type_name)) {
                if (vr.kind == ValueKind::Int) {
                    i64 iv = static_cast<i64>(vr.payload);
                    if (!check_int_range(gn.type_name, iv)) {
                        res_.diags.push_back({"E0304", gn.canonical_path,
                                              "integer " + std::to_string(iv) + " out of range for `" + gn.type_name + "`"});
                    }
                } else if (vr.kind == ValueKind::String) {
                    std::string_view sv = m_.str(static_cast<u32>(vr.payload));
                    u32 cp = 0;
                    if (!decode_single_utf8_codepoint(sv, cp)) {
                        res_.diags.push_back({"E0302", gn.canonical_path,
                                              "expected integer or single-codepoint string for `" + gn.type_name + "`"});
                    } else if (!check_int_range(gn.type_name, static_cast<i64>(cp))) {
                        res_.diags.push_back({"E0304", gn.canonical_path,
                                              "codepoint " + std::to_string(cp) + " out of range for `" + gn.type_name + "`"});
                    } else {
                        res_.evaluated[gn.canonical_path] = EvalValue::from_int(static_cast<i64>(cp));
                    }
                } else if (vr.kind == ValueKind::Float) {
                    res_.diags.push_back({"E0302", gn.canonical_path,
                                          "cannot assign float to integer Type `" + gn.type_name + "`"});
                }
            }
        }
    }

    // Pass 3: `${ref}` & `"${ref}"` evaluation (local -> Workspace -> EvalContext)
    std::optional<EvalValue> eval_ref_path(u32 from_node, u32 ref_id,
                                           std::unordered_set<std::string>& visiting) {
        std::string raw = m_.format_ref(ref_id);
        u32 tgt = resolve_ref_node(from_node, ref_id);
        if (tgt != 0) return eval_node_recursive(tgt, visiting);
        note_workspace_dep(from_node);
        if (const auto* wsym = resolve_ref_workspace(ref_id); wsym && wsym->value.kind != EvalKind::None) {
            return wsym->value;
        }
        if (auto it = ctx_.vars.find(raw); it != ctx_.vars.end()) {
            return it->second;
        }
        res_.diags.push_back({"E0201", res_.graph.nodes[from_node].canonical_path,
                              "unresolved eval reference `${" + raw + "}`"});
        return std::nullopt;
    }

    std::optional<EvalValue> eval_string_template(u32 from_node, std::string_view tpl,
                                                  std::unordered_set<std::string>& visiting) {
        if (tpl.find('$') == std::string_view::npos) return std::nullopt;
        std::string out;
        out.reserve(tpl.size());
        size_t i = 0;
        bool changed = false;
        while (i < tpl.size()) {
            if (tpl[i] == '$' && i + 1 < tpl.size() && tpl[i + 1] == '$') {
                out.push_back('$');
                i += 2;
                changed = true;
                continue;
            }
            if (tpl[i] == '$' && i + 1 < tpl.size() && tpl[i + 1] == '{') {
                size_t close = tpl.find('}', i + 2);
                if (close != std::string_view::npos) {
                    std::string expr(tpl.substr(i + 2, close - (i + 2)));
                    std::optional<EvalValue> v;
                    if (auto it = ctx_.vars.find(expr); it != ctx_.vars.end()) {
                        v = it->second;
                    } else if (u32 dep_nid = 0; res_.graph.lookup(expr, dep_nid)) {
                        note_dep(from_node, dep_nid);
                        v = eval_node_recursive(dep_nid, visiting);
                    } else if (ws_) {
                        note_workspace_dep(from_node);
                        if (const auto* ws = ws_->find(expr); ws && ws->value.kind != EvalKind::None) {
                            v = ws->value;
                        } else if (const auto* wu = ws_->find_via_usings(using_pkgs_, expr);
                                   wu && wu->value.kind != EvalKind::None) {
                            v = wu->value;
                        }
                    }
                    if (!v) {
                        u32 sc = res_.graph.nodes[from_node].parent_node;
                        while (true) {
                            u32 hit = find_child_by_name(sc, expr);
                            if (hit != 0) {
                                note_dep(from_node, hit);
                                v = eval_node_recursive(hit, visiting);
                                break;
                            }
                            if (sc == 0) break;
                            sc = res_.graph.nodes[sc].parent_node;
                        }
                    }
                    if (!v) {
                        note_dep(from_node, 0);
                        res_.diags.push_back({"E0201", res_.graph.nodes[from_node].canonical_path,
                                              "unresolved string interpolation `${" + expr + "}`"});
                    } else {
                        out += v->to_string();
                    }
                    changed = true;
                    i = close + 1;
                    continue;
                }
            }
            out.push_back(tpl[i++]);
        }
        if (!changed) return std::nullopt;
        return EvalValue::from_string(std::move(out));
    }

    std::optional<EvalValue> eval_node_recursive(u32 nid, std::unordered_set<std::string>& visiting) {
        const auto& gn = res_.graph.nodes[nid];
        if (auto it = res_.evaluated.find(gn.canonical_path); it != res_.evaluated.end()) {
            return it->second;
        }
        if (!visiting.insert(gn.canonical_path).second) {
            res_.diags.push_back({"E0307", gn.canonical_path,
                                  "evaluation cycle detected at `" + gn.canonical_path + "`"});
            return std::nullopt;
        }
        const auto& e = m_.entries[gn.entry_id];
        u32 vid = m_.value_of_entry(e);
        std::optional<EvalValue> result;
        if (vid != kNullId) {
            const auto& vr = m_.values[vid];
            if (vr.kind == ValueKind::Eval) {
                result = eval_ref_path(nid, static_cast<u32>(vr.payload), visiting);
                if (result && prof_.is_integer_scalar(gn.type_name) && result->kind == EvalKind::Int) {
                    if (!check_int_range(gn.type_name, result->int_val)) {
                        res_.diags.push_back({"E0304", gn.canonical_path,
                                              "evaluated integer " + std::to_string(result->int_val) +
                                                  " out of range for `" + gn.type_name + "`"});
                    }
                }
            } else if (vr.kind == ValueKind::Int) {
                result = EvalValue::from_int(static_cast<i64>(vr.payload));
            } else if (vr.kind == ValueKind::Float) {
                result = EvalValue::from_float(std::bit_cast<double>(vr.payload));
            } else if (vr.kind == ValueKind::String) {
                std::string_view sv = m_.str(static_cast<u32>(vr.payload));
                auto interp = eval_string_template(nid, sv, visiting);
                result = interp ? interp : EvalValue::from_string(std::string(sv));
            } else if (vr.kind == ValueKind::Ref) {
                std::string s = m_.format_ref(static_cast<u32>(vr.payload));
                if (s == "true") result = EvalValue::from_bool(true);
                else if (s == "false") result = EvalValue::from_bool(false);
            }
        }
        visiting.erase(gn.canonical_path);
        if (result) {
            res_.evaluated[gn.canonical_path] = *result;
        }
        return result;
    }

    void eval_node(u32 nid) {
        const auto& gn = res_.graph.nodes[nid];
        const auto& e = m_.entries[gn.entry_id];
        u32 vid = m_.value_of_entry(e);
        if (vid == kNullId) return;
        const auto& vr = m_.values[vid];
        if (vr.kind == ValueKind::Eval ||
            (vr.kind == ValueKind::String &&
             m_.str(static_cast<u32>(vr.payload)).find('$') != std::string_view::npos)) {
            std::unordered_set<std::string> visiting;
            (void)eval_node_recursive(nid, visiting);
        }
    }

    // Pass 4: Build neutral relationship edges
    void build_edges(u32 nid) {
        const auto& gn = res_.graph.nodes[nid];
        const auto& e = m_.entries[gn.entry_id];

        for (u32 i = 0; i < e.mounts_cnt; ++i) {
            const auto& mr = m_.mounts[m_.chld[e.mounts_off + i]];
            if (mr.is_ref) {
                res_.graph.edges.push_back(GraphEdge{nid, 0, "!" + m_.format_ref(mr.path), EdgeKind::Decorate});
            }
        }

        if (e.tail == kNullId) return;
        const auto& tr = m_.tails[e.tail];
        if (tr.kind == TailKind::In && tr.a != kNullId && m_.values[tr.a].kind == ValueKind::Ref) {
            u32 rid = static_cast<u32>(m_.values[tr.a].payload);
            u32 tgt = resolve_ref_node(nid, rid);
            std::string tpath = tgt ? res_.graph.nodes[tgt].canonical_path : m_.format_ref(rid);
            res_.graph.edges.push_back(GraphEdge{nid, tgt, tpath, EdgeKind::DataIn});
        } else if (tr.kind == TailKind::Out) {
            for (u32 i = 0; i < tr.b; ++i) {
                u32 rid = m_.chld[tr.a + i];
                u32 tgt = resolve_ref_node(nid, rid);
                std::string tpath = tgt ? res_.graph.nodes[tgt].canonical_path : m_.format_ref(rid);
                res_.graph.edges.push_back(GraphEdge{nid, tgt, tpath, EdgeKind::FlowOut});
            }
        } else if (tr.kind == TailKind::InOut && tr.a != kNullId) {
            u32 tgt = resolve_ref_node(nid, tr.a);
            std::string tpath = tgt ? res_.graph.nodes[tgt].canonical_path : m_.format_ref(tr.a);
            res_.graph.edges.push_back(GraphEdge{nid, tgt, tpath, EdgeKind::InOut});
        }
    }

    const Model& m_;
    /// Per-analysis memo of "names a closed Type accepts".
    /// `base` is always allowed so Overlay base fields do not trip E0312.
    const std::unordered_set<std::string>& known_names_for(
        const std::string& qname, const std::vector<profile::FieldDef>& fields) {
        auto it = known_names_cache_.find(qname);
        if (it != known_names_cache_.end()) return it->second;
        std::unordered_set<std::string> names;
        names.reserve(fields.size() + 1);
        for (const auto& f : fields) names.insert(f.name);
        names.insert("base");
        return known_names_cache_.emplace(qname, std::move(names)).first->second;
    }

    std::unordered_map<std::string, std::unordered_set<std::string>> known_names_cache_;
    /// Reused buffer for the rare composite reference in record field checks.
    std::string owned_ref_scratch_;

    const profile::ProfileIndex& prof_;
    const EvalContext& ctx_;
    const Workspace* ws_;
    const ValidationRegistry* validators_;
    SemaEntryCache* cache_ = nullptr;
    const std::vector<u64>* precomputed_root_hashes_ = nullptr;
    std::string pkg_;
    std::vector<std::string> using_pkgs_;
    using NameIndex = std::unordered_map<std::string_view, u32>;
    struct Scope {
        u32 offset = 0, count = 0;
        bool list = false;
        mutable std::unique_ptr<NameIndex> names = nullptr;
    };
    std::vector<Scope> scopes_;
    std::vector<u32> children_;
    std::vector<u32> node_to_root_idx_;
    std::vector<std::string> root_paths_;
    mutable std::vector<std::unordered_set<std::string>> root_deps_;
    mutable std::vector<bool> root_has_unresolved_;
    mutable std::vector<bool> root_has_workspace_ref_;
    SemaResult res_;
};

}  // namespace

SemaResult analyze(const Model& m, const profile::ProfileIndex& prof,
                   const EvalContext& ctx, const Workspace* workspace,
                   const ValidationRegistry* validators,
                   SemaEntryCache* entry_cache,
                   const std::vector<u64>* precomputed_root_hashes) {
    return Analyzer(m, prof, ctx, workspace, validators, entry_cache, precomputed_root_hashes).run();
}

}  // namespace vsl::sema
