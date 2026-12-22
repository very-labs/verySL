#include "vsl/compose/composer.hpp"

#include "vsl/model/hash.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/wire/vslb.hpp"

#include <cstddef>
#include <exception>
#include <span>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace vsl::compose {

namespace {

std::string entry_key(const Model& m, u32 eid) {
    if (eid == kNullId || eid >= m.entries.size()) return {};
    const u32 h = m.entries[eid].head;
    return h != kNullId ? m.format_ref(h) : std::string{};
}

bool has_mount(const Model& m, u32 eid, std::string_view name) {
    return m.find_entry_mount(eid, name) != kNullId;
}

bool variant_matches(const Model& m,
                     u32 eid,
                     const std::unordered_map<std::string, std::string>& variants) {
    if (m.find_entry_mount(eid, "Variant") == kNullId) return true;
    auto set_name = m.find_mount_string_field(eid, "Variant", "set");
    auto val_name = m.find_mount_string_field(eid, "Variant", "value");
    if (!set_name || !val_name) return true;
    auto it = variants.find(std::string(*set_name));
    if (it == variants.end()) return false;
    return it->second == *val_name;
}

constexpr int kMaxComposeDepth = 128;

bool is_layer_reset(const Model& m, u32 id) {
    if (!id || id >= m.entries.size()) return false;
    const auto& e = m.entries[id];
    if (e.mounts_cnt != 1 || e.mounts_off >= m.chld.size() || e.tail || e.params || e.typeargs_cnt) return false;
    const auto name = entry_key(m, id);
    if (name != "__VslLayer" && !(name.starts_with("__VslLayer_") && name.size() > 11 &&
        name.find_first_not_of("0123456789", 11) == std::string::npos)) return false;
    const auto mid = m.chld[e.mounts_off];
    if (!mid || mid >= m.mounts.size()) return false;
    const auto& mount = m.mounts[mid];
    return !mount.is_ref && mount.payload_kind == MountPayloadKind::None &&
           m.format_ref(mount.path) == "ResetLayer";
}

bool entry_shell_matches(const Model& a, u32 aeid, const Model& b, u32 beid) {
    if (aeid >= a.entries.size() || beid >= b.entries.size()) return false;
    Model sa, sb;
    sa.root_entries.push_back(sa.clone_entry_shell_from(a, aeid));
    sb.root_entries.push_back(sb.clone_entry_shell_from(b, beid));
    if (!sa.structural_equals(sb)) return false;
    // Also compare declared type when Typed tail is present.
    const u32 atid = a.entries[aeid].tail;
    const u32 btid = b.entries[beid].tail;
    const bool a_typed = atid != kNullId && atid < a.tails.size() && a.tails[atid].kind == TailKind::Typed;
    const bool b_typed = btid != kNullId && btid < b.tails.size() && b.tails[btid].kind == TailKind::Typed;
    if (a_typed != b_typed) return false;
    const auto inner_a = a_typed ? a.tails[atid].b : atid;
    const auto inner_b = b_typed ? b.tails[btid].b : btid;
    if (a.tails[inner_a].kind != b.tails[inner_b].kind) return false;
    // An Out tail also carries targets. Replace it as a unit.
    if (a.tails[inner_a].kind == TailKind::Out) return false;
    if (a_typed) {
        Model ta, tb;
        const u32 ea = ta.reserve_entry();
        TailRec tr_a;
        tr_a.kind = TailKind::Typed;
        tr_a.a = ta.clone_type_from(a, a.tails[atid].a);
        ta.entries[ea].tail = ta.add_tail(tr_a);
        ta.root_entries.push_back(ea);

        const u32 eb = tb.reserve_entry();
        TailRec tr_b;
        tr_b.kind = TailKind::Typed;
        tr_b.a = tb.clone_type_from(b, b.tails[btid].a);
        tb.entries[eb].tail = tb.add_tail(tr_b);
        tb.root_entries.push_back(eb);
        if (!ta.structural_equals(tb)) return false;
    }
    return true;
}

// Merge `src_eids` from `src` into `dst_eids` (living in `dst`), recursively merging
// matching-key containers unless the stronger entry carries `#[Reset]` or `#[Inactive]`.
void merge_entry_list(Model& dst,
                      std::vector<u32>& dst_eids,
                      const Model& src,
                      std::span<const u32> src_eids,
                      int depth = 0) {
    if (depth > kMaxComposeDepth) throw std::runtime_error("compose: nesting depth exceeds limit");
    std::unordered_map<std::string, size_t> dst_idx;
    dst_idx.reserve(dst_eids.size() * 2 + 4);
    for (size_t i = 0; i < dst_eids.size(); ++i) {
        std::string k = entry_key(dst, dst_eids[i]);
        if (!k.empty()) dst_idx.emplace(k, i);
    }

    for (u32 seid : src_eids) {
        if (seid == kNullId || seid >= src.entries.size()) continue;
        std::string k = entry_key(src, seid);
        auto it = k.empty() ? dst_idx.end() : dst_idx.find(k);
        if (it == dst_idx.end()) {
            const u32 cloned = dst.clone_entry_from(src, seid);
            dst_eids.push_back(cloned);
            continue;
        }

        const size_t pos = it->second;
        const u32 deid = dst_eids[pos];
        const bool reset_self = has_mount(src, seid, "Reset") || has_mount(src, seid, "Inactive");
        const u32 dbody = dst.body_container_of(deid);
        const u32 sbody = src.body_container_of(seid);

        if (!reset_self && dbody != kNullId && sbody != kNullId && !has_mount(dst, deid, "Inactive") &&
            dst.containers[dbody].kind == ContainerKind::Brace && src.containers[sbody].kind == ContainerKind::Brace) {
            // Recursive Over merge on child containers.
            auto children = dst.container_entries(dbody);
            std::vector<u32> merged_children(children.begin(), children.end());
            merge_entry_list(dst, merged_children, src, src.container_entries(sbody), depth + 1);
            auto [noff, ncnt] = dst.push_chld(merged_children);
            dst.containers[dbody].entries_off = noff;
            dst.containers[dbody].entries_cnt = ncnt;
        } else {
            dst_eids[pos] = dst.clone_entry_from(src, seid);
        }
    }
}

void prune_entries_recursive(Model& m,
                             std::vector<u32>& eids,
                             const std::unordered_map<std::string, std::string>& variants,
                             bool prune_variants,
                             bool prune_inactive,
                             int depth = 0) {
    if (depth > kMaxComposeDepth) throw std::runtime_error("compose: nesting depth exceeds limit");
    std::vector<u32> kept;
    kept.reserve(eids.size());
    for (u32 eid : eids) {
        if (eid == kNullId || eid >= m.entries.size()) continue;
        if (prune_inactive && has_mount(m, eid, "Inactive")) continue;
        if (prune_variants && !variant_matches(m, eid, variants)) continue;
        if (!prune_variants) {
            // Reset has already taken effect. Keep the remaining decorators in order.
            auto& e = m.entries[eid];
            while (const u32 reset = m.find_entry_mount(eid, "Reset")) {
                std::vector<u32> keep;
                for (u32 mid : m.expanded_mounts(e.mounts_off, e.mounts_cnt)) {
                    if (mid != reset) keep.push_back(mid);
                }
                auto [off, cnt] = m.push_chld(keep);
                e.mounts_off = off;
                e.mounts_cnt = cnt;
            }
        }
        const u32 body = m.body_container_of(eid);
        if (body != kNullId && body < m.containers.size()) {
            auto children = m.container_entries(body);
            std::vector<u32> ch(children.begin(), children.end());
            prune_entries_recursive(m, ch, variants, prune_variants, prune_inactive, depth + 1);
            auto [noff, ncnt] = m.push_chld(ch);
            m.containers[body].entries_off = noff;
            m.containers[body].entries_cnt = ncnt;
        }
        kept.push_back(eid);
    }
    eids = std::move(kept);
}

u32 make_tombstone_entry(Model& out, const Model& base, u32 base_eid) {
    const u32 eid = out.reserve_entry();
    if (base_eid != kNullId && base_eid < base.entries.size()) {
        out.entries[eid].head = out.clone_ref_from(base, base.entries[base_eid].head);
    }
    // In a value container a bare identifier parses as a reference, losing
    // the key needed to match the tombstone against the weaker layer.
    out.entries[eid].tail = out.add_tail(TailRec{TailKind::Bind, out.add_value(ValueRec{.kind = ValueKind::Int})});

    RefRec mref;
    mref.scope = RefScope::None;
    PartRec mp;
    mp.sep = PartSep::First;
    mp.name = out.intern_string("Inactive");
    mp.ordinal = kNoOrdinal;
    const u32 pid = out.add_part(mp);
    auto [poff, pcnt] = out.push_chld({pid});
    mref.parts_off = poff;
    mref.parts_cnt = pcnt;

    MountRec mr;
    mr.path = out.add_ref(mref);
    mr.payload_kind = MountPayloadKind::None;
    const u32 mid = out.add_mount(mr);
    auto [moff, mcnt] = out.push_chld({mid});
    out.entries[eid].mounts_off = moff;
    out.entries[eid].mounts_cnt = mcnt;
    return eid;
}

void attach_reset_mount(Model& out, u32 eid) {
    if (eid == kNullId || eid >= out.entries.size()) return;
    if (has_mount(out, eid, "Reset")) return;
    RefRec mref;
    mref.scope = RefScope::None;
    PartRec mp;
    mp.sep = PartSep::First;
    mp.name = out.intern_string("Reset");
    mp.ordinal = kNoOrdinal;
    const u32 pid = out.add_part(mp);
    auto [poff, pcnt] = out.push_chld({pid});
    mref.parts_off = poff;
    mref.parts_cnt = pcnt;

    MountRec mr;
    mr.path = out.add_ref(mref);
    mr.payload_kind = MountPayloadKind::None;
    const u32 mid = out.add_mount(mr);

    std::vector<u32> mids;
    const auto& e = out.entries[eid];
    for (u32 i = 0; i < e.mounts_cnt; ++i) {
        const size_t pos = static_cast<size_t>(e.mounts_off) + i;
        if (pos < out.chld.size()) mids.push_back(out.chld[pos]);
    }
    mids.push_back(mid);
    auto [moff, mcnt] = out.push_chld(mids);
    out.entries[eid].mounts_off = moff;
    out.entries[eid].mounts_cnt = mcnt;
}

// A keyed overlay can delete in place and append, but cannot move existing
// entries. Anonymous and repeated keys require replacing the containing list.
bool diff_entry_lists_sparse(const Model& base,
                             std::span<const u32> base_eids,
                             const HashTable& base_hashes,
                             const Model& edited,
                             std::span<const u32> edit_eids,
                             const HashTable& edit_hashes,
                             Model& out,
                             std::vector<u32>& out_eids,
                             int depth = 0) {
    if (depth > kMaxComposeDepth) return false;
    std::unordered_map<std::string, u32> base_map;
    base_map.reserve(base_eids.size());
    for (u32 eid : base_eids) {
        std::string k = entry_key(base, eid);
        if (k.empty() || !base_map.emplace(k, eid).second) return false;
    }

    std::unordered_set<std::string> seen_in_edited;
    seen_in_edited.reserve(edit_eids.size());
    size_t cursor = 0;
    for (u32 eeid : edit_eids) {
        if (eeid == kNullId || eeid >= edited.entries.size()) continue;
        std::string k = entry_key(edited, eeid);
        if (k.empty() || !seen_in_edited.insert(k).second) return false;

        auto it = base_map.find(k);
        if (it == base_map.end()) {
            cursor = base_eids.size();
            out_eids.push_back(out.clone_entry_from(edited, eeid));
            continue;
        }

        const u32 beid = it->second;
        while (cursor < base_eids.size() && base_eids[cursor] != beid) ++cursor;
        if (cursor == base_eids.size()) return false;
        ++cursor;
        if (beid < base_hashes.entry_hashes.size() && eeid < edit_hashes.entry_hashes.size() &&
            base_hashes.entry_hashes[beid] == edit_hashes.entry_hashes[eeid]) {
            continue;  // unchanged subtree
        }

        const u32 bbody = base.body_container_of(beid);
        const u32 ebody = edited.body_container_of(eeid);
        if (bbody != kNullId && ebody != kNullId &&
            bbody < base.containers.size() && ebody < edited.containers.size() &&
            entry_shell_matches(base, beid, edited, eeid) &&
            base.containers[bbody].kind == ContainerKind::Brace && edited.containers[ebody].kind == ContainerKind::Brace &&
            base.containers[bbody].role == edited.containers[ebody].role) {
            std::vector<u32> och;
            const auto bch = base.container_entries(bbody);
            const auto ech = edited.container_entries(ebody);

            if (!diff_entry_lists_sparse(base, bch, base_hashes, edited, ech, edit_hashes, out, och,
                                         depth + 1)) {
                const u32 full = out.clone_entry_from(edited, eeid);
                attach_reset_mount(out, full);
                out_eids.push_back(full);
            } else if (!och.empty()) {
                const u32 sparse_eid = out.clone_entry_shell_from(edited, eeid);
                const u32 sparse_cont = out.reserve_container();
                out.containers[sparse_cont].kind = edited.containers[ebody].kind;
                out.containers[sparse_cont].role = edited.containers[ebody].role;
                auto [coff, ccnt] = out.push_chld(och);
                out.containers[sparse_cont].entries_off = coff;
                out.containers[sparse_cont].entries_cnt = ccnt;

                const auto& outer = edited.tails[edited.entries[eeid].tail];
                const bool typed = outer.kind == TailKind::Typed;
                TailRec bt;
                bt.kind = typed ? edited.tails[outer.b].kind : outer.kind;
                bt.a = bt.kind == TailKind::Body ? sparse_cont :
                    out.add_value(ValueRec{sparse_cont, 0, ValueKind::Container});
                u32 tid = out.add_tail(bt);
                if (typed) tid = out.add_tail(TailRec{TailKind::Typed,
                    out.clone_type_from(edited, outer.a), tid});
                out.entries[sparse_eid].tail = tid;
                out_eids.push_back(sparse_eid);
            }
        } else {
            // Shell/type/mounts/container-kind changed: emit full replacement with #[Reset].
            const u32 full_eid = out.clone_entry_from(edited, eeid);
            if (bbody && ebody && edited.containers[ebody].kind == ContainerKind::Brace) attach_reset_mount(out, full_eid);
            out_eids.push_back(full_eid);
        }
    }

    // Emit `#[Inactive]` tombstones for entries deleted from `base`.
    for (u32 beid : base_eids) {
        std::string k = entry_key(base, beid);
        if (!k.empty() && seen_in_edited.count(k) == 0) {
            out_eids.push_back(make_tombstone_entry(out, base, beid));
        }
    }
    return true;
}

}  // namespace

void MemoryLayerResolver::add_text_layer(std::string path, std::string vsl_text) {
    text_layers_[std::move(path)] = std::move(vsl_text);
}

void MemoryLayerResolver::add_vslb_layer(std::string path, std::vector<u8> vslb_bytes) {
    vslb_layers_[std::move(path)] = std::move(vslb_bytes);
}

void MemoryLayerResolver::add_model_layer(std::string path, Model model) {
    model_layers_[std::move(path)] = std::move(model);
}

bool MemoryLayerResolver::resolve_layer(std::string_view layer_path,
                                        Model& out_model,
                                        std::string& err) const {
    const std::string key(layer_path);
    if (auto it = model_layers_.find(key); it != model_layers_.end()) {
        out_model = it->second;
        return true;
    }
    if (auto it = vslb_layers_.find(key); it != vslb_layers_.end()) {
        try {
            out_model = wire::decode(it->second);
            return true;
        } catch (const std::exception& ex) {
            err = std::string("failed to decode vslb layer `") + key + "`: " + ex.what();
            return false;
        }
    }
    if (auto it = text_layers_.find(key); it != text_layers_.end()) {
        auto parsed = text::parse_text(it->second);
        if (parsed.diags.has_errors()) {
            std::string msg = parsed.diags.items.front().message;
            for (const auto& d : parsed.diags.items) {
                if (d.severity == text::Severity::Error) {
                    msg = d.message;
                    break;
                }
            }
            err = "parse error in layer `" + key + "`: " + msg;
            return false;
        }
        out_model = std::move(parsed.model);
        return true;
    }
    err = "layer not found: " + key;
    return false;
}

ComposeResult compose_layers(const ILayerResolver& resolver, const ComposeOptions& opts) {
    ComposeResult res;
    std::vector<Model> loaded;
    loaded.reserve(opts.sublayers.size());
    for (const auto& lp : opts.sublayers) {
        Model m;
        std::string err;
        if (!resolver.resolve_layer(lp, m, err)) {
            res.errors.push_back(std::move(err));
            return res;
        }
        res.applied_layers.push_back(lp);
        loaded.push_back(std::move(m));
    }
    auto merged = compose_models(loaded, opts.variants, opts.prune_inactive);
    merged.applied_layers = std::move(res.applied_layers);
    return merged;
}

ComposeResult compose_models(const std::vector<Model>& layers,
                             const std::unordered_map<std::string, std::string>& variants,
                             bool prune_inactive) {
    ComposeResult res;
    if (layers.empty()) {
        res.ok = true;
        return res;
    }

    try {
    Model out;
    for (const auto& layer : layers) {
        // Filter #[Variant] per layer BEFORE merging so same-name variants never collide.
        Model filtered = layer;
        if (auto errors = filtered.metadata_errors(); !errors.empty()) {
            res.errors = std::move(errors);
            return res;
        }
        // A root list has no parent on which to put #[Reset]. Reserve only this
        // exact leading directive, including its otherwise empty entry shell.
        bool replace = &layer == &layers.front();
        if (!replace && !filtered.root_entries.empty() && is_layer_reset(filtered, filtered.root_entries.front())) {
            filtered.root_entries.erase(filtered.root_entries.begin());
            replace = true;
        }
        prune_entries_recursive(filtered, filtered.root_entries, variants,
                                /*prune_variants=*/true, /*prune_inactive=*/false);
        if (replace) {
            out = std::move(filtered);
            continue;
        }
        filtered.disambiguate_metadata(out);
        for (u32 id : filtered.metadata_decls) out.metadata_decls.push_back(out.clone_entry_from(filtered, id));
        auto copy_mounts = [&](u32 off, u32 cnt) {
            std::vector<u32> ids;
            for (u32 i = 0; i < cnt; ++i)
                ids.push_back(out.clone_mount_from(filtered, filtered.chld[off + i]));
            return out.push_chld(ids);
        };
        if (out.package_ref == kNullId && filtered.package_ref != kNullId) {
            out.package_ref = out.clone_ref_from(filtered, filtered.package_ref);
            auto [off, cnt] = copy_mounts(filtered.package_mounts_off, filtered.package_mounts_cnt);
            out.package_mounts_off = off;
            out.package_mounts_cnt = cnt;
        }
        for (const auto& u : filtered.usings) {
            auto [off, cnt] = copy_mounts(u.mounts_off, u.mounts_cnt);
            out.usings.push_back({out.clone_ref_from(filtered, u.ref), off, cnt});
        }
        merge_entry_list(out, out.root_entries, filtered, filtered.root_entries);
    }

    prune_entries_recursive(out, out.root_entries, variants,
                            /*prune_variants=*/false, prune_inactive);
    res.model = out.compact();
    res.ok = true;
    return res;
    } catch (const std::exception& ex) {
        res.ok = false;
        res.errors.push_back(ex.what());
        return res;
    }
}

Model compute_sparse_over(const Model& base, const Model& edited) {
    if (&base == &edited || base.structural_equals(edited)) return {};
    Model out;
    // The list diff checks representability at each level. Unchanged frames
    // are inherited, so there is no need to build a second composed document.
    if (edited.metadata_decls.empty() && base.frame_equals(edited)) {
        const HashTable bh = compute_hashes(base);
        const HashTable eh = compute_hashes(edited);
        if (diff_entry_lists_sparse(base, base.root_entries, bh, edited, edited.root_entries, eh,
                                    out, out.root_entries) &&
            (out.root_entries.empty() || !is_layer_reset(out, out.root_entries.front())))
            return out.compact();
    }

    // Root reorder, ambiguous identities, or changed document frames.
    Model replacement = edited.compact();
    static const auto directive = text::parse_text("#[ResetLayer]\n__VslLayer\n");
    const u32 marker = replacement.clone_entry_from(directive.model, directive.model.root_entries.front());
    std::unordered_set<std::string> keys;
    for (u32 id : replacement.root_entries) keys.insert(entry_key(replacement, id));
    if (keys.contains("__VslLayer")) {
        std::string key;
        size_t n = 0;
        do { key = "__VslLayer_" + std::to_string(++n); } while (keys.contains(key));
        const auto& ref = replacement.refs[replacement.entries[marker].head];
        replacement.parts[replacement.chld[ref.parts_off]].name = replacement.intern_string(key);
    }
    replacement.root_entries.insert(replacement.root_entries.begin(), marker);
    return replacement;
}

}  // namespace vsl::compose
