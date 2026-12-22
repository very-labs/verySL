#include "vsl/rules/pipeline.hpp"
#include "vsl/rules/expand_arena.hpp"

#include <algorithm>
#include <cstdlib>
#include <unordered_set>

namespace vsl::rules {

Provenance RuleContext::make_provenance(u32 origin_node_id,
                                        const std::string& rule_id,
                                        Stage stage) const {
    Provenance p;
    p.rule_id = rule_id;
    p.stage = stage;
    if (origin_node_id > 0 && origin_node_id < graph.nodes.size()) {
        const auto& orig = graph.nodes[origin_node_id];
        p.origin_path = orig.canonical_path;
        p.origin_entry_id = orig.entry_id;
        if (auto it = node_provenance.find(origin_node_id); it != node_provenance.end()) {
            p.chain = it->second.chain;
            p.chain.push_back(it->second.rule_id);
            p.origin_path = it->second.origin_path;
            p.origin_entry_id = it->second.origin_entry_id;
        }
    }
    return p;
}

u32 RuleContext::emit_derived_node(u32 origin_node_id,
                                   const std::string& rule_id,
                                   Stage stage,
                                   const std::string& name,
                                   const std::string& type_name) {
    Provenance prov = make_provenance(origin_node_id, rule_id, stage);
    std::string base_path = (origin_node_id > 0 && origin_node_id < graph.nodes.size())
                                ? graph.nodes[origin_node_id].canonical_path
                                : std::string();
    std::string cpath = base_path + "/$" + name;
    u32 nid = static_cast<u32>(graph.nodes.size());
    sema::GraphNode gn;
    gn.id = nid;
    gn.entry_id = prov.origin_entry_id;
    gn.parent_node = origin_node_id;
    gn.name = name;
    gn.canonical_path = cpath;
    gn.type_name = type_name;
    graph.nodes.push_back(gn);
    // Derived nodes are indexed by the same package-local key as scope-tree nodes.
    {
        const auto key = graph.local_key(cpath);
        graph.path_to_node[std::string(key.value_or(std::string_view(cpath)))] = nid;
    }
    if (edge_index_built_) grow_edge_index(static_cast<u32>(graph.nodes.size()));
    node_provenance.emplace(nid, std::move(prov));
    return nid;
}

size_t RuleContext::emit_derived_edge(u32 origin_node_id,
                                      const std::string& rule_id,
                                      Stage stage,
                                      u32 from_node,
                                      u32 to_node,
                                      sema::EdgeKind kind) {
    Provenance prov = make_provenance(origin_node_id, rule_id, stage);
    std::string to_path = (to_node > 0 && to_node < graph.nodes.size())
                              ? graph.nodes[to_node].canonical_path
                              : std::string();
    size_t idx = graph.edges.size();
    graph.edges.push_back(sema::GraphEdge{from_node, to_node, std::move(to_path), kind});
    edge_provenance.emplace(idx, std::move(prov));
    if (edge_index_built_) {
        grow_edge_index(static_cast<u32>(graph.nodes.size()));
        const u32 e = static_cast<u32>(idx);
        if (from_node < out_edges_.size()) out_edges_[from_node].push_back(e);
        if (to_node < in_edges_.size()) in_edges_[to_node].push_back(e);
    }
    return idx;
}

void RuleContext::emit_preview_port(u32 target_node_id,
                                    const std::string& rule_id,
                                    const std::string& port_name,
                                    const std::string& port_type,
                                    profile::FieldDir dir) {
    DerivedPort dp;
    dp.name = port_name;
    dp.type = port_type;
    dp.dir = dir;
    dp.provenance = make_provenance(target_node_id, rule_id, Stage::R2_Preview);
    preview_ports[target_node_id].push_back(std::move(dp));
}

void RuleContext::grow_edge_index(u32 node_count) const {
    if (in_edges_.size() < node_count) in_edges_.resize(node_count);
    if (out_edges_.size() < node_count) out_edges_.resize(node_count);
}

void RuleContext::ensure_edge_index() const {
    if (edge_index_built_) return;
    grow_edge_index(static_cast<u32>(graph.nodes.size()));
    for (u32 i = 0; i < static_cast<u32>(graph.edges.size()); ++i) {
        const auto& e = graph.edges[i];
        if (e.from_node < out_edges_.size()) out_edges_[e.from_node].push_back(i);
        if (e.to_node < in_edges_.size()) in_edges_[e.to_node].push_back(i);
    }
    edge_index_built_ = true;
}

std::vector<const sema::GraphEdge*> RuleContext::outgoing_edges(u32 node_id) const {
    ensure_edge_index();
    std::vector<const sema::GraphEdge*> out;
    if (node_id >= out_edges_.size()) return out;
    out.reserve(out_edges_[node_id].size());
    for (u32 ei : out_edges_[node_id]) {
        if (ei < graph.edges.size() && graph.edges[ei].from_node == node_id) {
            out.push_back(&graph.edges[ei]);
        }
    }
    return out;
}

std::vector<const sema::GraphEdge*> RuleContext::incoming_edges(u32 node_id) const {
    ensure_edge_index();
    std::vector<const sema::GraphEdge*> out;
    if (node_id >= in_edges_.size()) return out;
    out.reserve(in_edges_[node_id].size());
    for (u32 ei : in_edges_[node_id]) {
        if (ei < graph.edges.size() && graph.edges[ei].to_node == node_id) {
            out.push_back(&graph.edges[ei]);
        }
    }
    return out;
}

void RuleContext::rebuild_edge_index() const {
    in_edges_.clear();
    out_edges_.clear();
    edge_index_built_ = false;
    ensure_edge_index();
}

size_t RuleContext::rewire_incoming(u32 old_node, u32 new_target) {
    if (old_node == 0 || new_target == 0 || new_target >= graph.nodes.size()) return 0;
    if (old_node == new_target) return 0;
    ensure_edge_index();
    grow_edge_index(static_cast<u32>(graph.nodes.size()));
    if (old_node >= in_edges_.size()) return 0;

    const std::string& new_path = graph.nodes[new_target].canonical_path;
    size_t count = 0;
    std::vector<u32> remaining;
    for (u32 ei : in_edges_[old_node]) {
        if (ei >= graph.edges.size()) continue;
        auto& e = graph.edges[ei];
        if (e.to_node != old_node) continue;  // drop stale index entry
        if (e.from_node == new_target) {
            remaining.push_back(ei);  // self edge we must not create; stays attached to old_node
            continue;
        }
        e.to_node = new_target;
        e.to_path = new_path;
        in_edges_[new_target].push_back(ei);
        ++count;
    }
    in_edges_[old_node].swap(remaining);
    return count;
}

size_t RuleContext::rewire_outgoing(u32 old_node, u32 new_source) {
    if (old_node == 0 || new_source == 0 || new_source >= graph.nodes.size()) return 0;
    if (old_node == new_source) return 0;
    ensure_edge_index();
    grow_edge_index(static_cast<u32>(graph.nodes.size()));
    if (old_node >= out_edges_.size()) return 0;

    size_t count = 0;
    std::vector<u32> remaining;
    for (u32 ei : out_edges_[old_node]) {
        if (ei >= graph.edges.size()) continue;
        auto& e = graph.edges[ei];
        if (e.from_node != old_node) continue;  // drop stale index entry
        if (e.to_node == new_source) {
            remaining.push_back(ei);  // self edge we must not create; stays attached to old_node
            continue;
        }
        e.from_node = new_source;
        out_edges_[new_source].push_back(ei);
        ++count;
    }
    out_edges_[old_node].swap(remaining);
    return count;
}

void RuleRegistry::register_pass(std::shared_ptr<IRulePass> pass) {
    if (!pass) return;
    unregister_pass(pass->id());
    passes_.push_back(std::move(pass));
    std::sort(passes_.begin(), passes_.end(), [](const auto& a, const auto& b) {
        if (a->stage() != b->stage()) return static_cast<u8>(a->stage()) < static_cast<u8>(b->stage());
        if (a->priority() != b->priority()) return a->priority() < b->priority();
        return a->id() < b->id();
    });
    ++generation_;
}

bool RuleRegistry::unregister_pass(std::string_view id) {
    auto it = std::remove_if(passes_.begin(), passes_.end(),
                             [&](const auto& p) { return p->id() == id; });
    if (it == passes_.end()) return false;
    passes_.erase(it, passes_.end());
    ++generation_;
    return true;
}

namespace {

std::string trim_sv(std::string_view sv) {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) sv.remove_suffix(1);
    return std::string(sv);
}

std::optional<std::string> find_direct_field_value(const RuleContext& ctx, u32 node_id, std::string_view fname) {
    const auto& gn = ctx.graph.nodes[node_id];
    if (auto mit = ctx.sema.materialized_fields.find(gn.canonical_path);
        mit != ctx.sema.materialized_fields.end()) {
        if (auto fit = mit->second.find(std::string(fname)); fit != mit->second.end()) {
            return fit->second;
        }
    }
    if (gn.entry_id == kNullId || gn.entry_id >= ctx.model.entries.size()) return std::nullopt;
    const auto& e = ctx.model.entries[gn.entry_id];
    u32 blk = kNullId;
    if (e.tail != kNullId) {
        const auto& t = ctx.model.tails[e.tail];
        if (t.kind == TailKind::Typed && t.b != kNullId) {
            const auto& init = ctx.model.tails[t.b];
            if (init.kind == TailKind::Bare && init.a != kNullId &&
                ctx.model.values[init.a].kind == ValueKind::Container) {
                blk = static_cast<u32>(ctx.model.values[init.a].payload);
            }
        } else if (t.kind == TailKind::Bare && t.a != kNullId &&
                   ctx.model.values[t.a].kind == ValueKind::Container) {
            blk = static_cast<u32>(ctx.model.values[t.a].payload);
        }
    }
    if (blk == kNullId) return std::nullopt;
    const auto& c = ctx.model.containers[blk];
    for (u32 i = 0; i < c.entries_cnt; ++i) {
        const auto& me = ctx.model.entries[ctx.model.chld[c.entries_off + i]];
        if (me.head != kNullId && ctx.model.format_ref(me.head) == fname && me.tail != kNullId) {
            const auto& mtr = ctx.model.tails[me.tail];
            u32 vid = (mtr.kind == TailKind::Bind || mtr.kind == TailKind::In) ? mtr.a
                      : ((mtr.kind == TailKind::Typed && mtr.b != kNullId) ? ctx.model.tails[mtr.b].a : kNullId);
            if (vid != kNullId) {
                const auto& v = ctx.model.values[vid];
                if (v.kind == ValueKind::String) return std::string(ctx.model.str(static_cast<u32>(v.payload)));
                if (v.kind == ValueKind::Ref) return ctx.model.format_ref(static_cast<u32>(v.payload));
                if (v.kind == ValueKind::Int) return std::to_string(static_cast<i64>(v.payload));
            }
        }
    }
    return std::nullopt;
}

bool node_has_decorator(const RuleContext& ctx, u32 node_id, std::string_view deco_name) {
    // Derived nodes do not inherit their origin AST entry's decorator mounts.
    if (ctx.node_provenance.count(node_id) > 0) return false;
    const auto& gn = ctx.graph.nodes[node_id];
    if (gn.entry_id == kNullId || gn.entry_id >= ctx.model.entries.size()) return false;
    return ctx.model.find_entry_mount(gn.entry_id, deco_name) != kNullId;
}

bool node_matches_pattern(const RuleContext& ctx, u32 node_id, std::string_view match) {
    if (match.empty()) return false;
    const auto& gn = ctx.graph.nodes[node_id];
    if (match.rfind("trait:", 0) == 0) {
        std::string_view tr = match.substr(6);
        const auto* td = ctx.profile.find_type(gn.type_name);
        if (!td) return false;
        return std::find(td->traits.begin(), td->traits.end(), tr) != td->traits.end();
    }
    if (match[0] == '@') {
        return node_has_decorator(ctx, node_id, match.substr(1));
    }
    return gn.type_name == match || gn.name == match;
}

bool parse_guard_i64(std::string_view s, i64& out) {
    if (s.empty()) return false;
    std::string tmp(s);
    char* end = nullptr;
    long long v = std::strtoll(tmp.c_str(), &end, 0);  // supports decimal & 0x hex
    if (!end || static_cast<size_t>(end - tmp.c_str()) != tmp.size()) return false;
    out = static_cast<i64>(v);
    return true;
}

std::string unquote_guard_val(std::string v) {
    v = trim_sv(v);
    if (v.size() >= 2 && ((v.front() == '"' && v.back() == '"') ||
                          (v.front() == '\'' && v.back() == '\''))) {
        return v.substr(1, v.size() - 2);
    }
    return v;
}

bool eval_field_cmp(const RuleContext& ctx, u32 node_id,
                    std::string field, std::string_view op, std::string rhs) {
    field = trim_sv(field);
    if (!field.empty() && field[0] == '.') field = field.substr(1);
    rhs = unquote_guard_val(std::move(rhs));
    auto actual = find_direct_field_value(ctx, node_id, field);
    if (!actual.has_value()) return (op == "!=");

    if (op == "==") return *actual == rhs;
    if (op == "!=") return *actual != rhs;

    i64 lv = 0, rv = 0;
    if (!parse_guard_i64(*actual, lv) || !parse_guard_i64(rhs, rv)) return false;
    if (op == ">=") return lv >= rv;
    if (op == "<=") return lv <= rv;
    if (op == ">") return lv > rv;
    if (op == "<") return lv < rv;
    if (op == "&") return (static_cast<u64>(lv) & static_cast<u64>(rv)) != 0;
    return false;
}

bool eval_single_guard(const RuleContext& ctx, u32 node_id, std::string expr) {
    expr = trim_sv(expr);
    if (expr.empty()) return true;
    if (expr[0] == '!') return !eval_single_guard(ctx, node_id, expr.substr(1));

    // Infix comparison / bitwise forms: `Version >= 2`, `.Flags & 0x04`, `Codec != "raw"`
    const std::string_view ops[] = {"==", "!=", ">=", "<=", ">", "<", "&"};
    if (expr.find('(') == std::string::npos) {
        for (std::string_view op : ops) {
            size_t p = expr.find(op);
            if (p != std::string::npos) {
                return eval_field_cmp(ctx, node_id, expr.substr(0, p), op,
                                      expr.substr(p + op.size()));
            }
        }
        return true;
    }

    size_t lp = expr.find('(');
    size_t rp = expr.rfind(')');
    if (lp == std::string::npos || rp == std::string::npos || rp <= lp) return true;
    std::string fn = trim_sv(expr.substr(0, lp));
    std::string args = trim_sv(expr.substr(lp + 1, rp - lp - 1));
    const auto& gn = ctx.graph.nodes[node_id];

    if (fn == "has_field") {
        std::string f = trim_sv(args);
        if (!f.empty() && f[0] == '.') f = f.substr(1);
        return find_direct_field_value(ctx, node_id, f).has_value();
    }
    auto split2 = [&](std::string& k, std::string& v) -> bool {
        size_t comma = args.find(',');
        if (comma == std::string::npos) return false;
        k = trim_sv(args.substr(0, comma));
        v = trim_sv(args.substr(comma + 1));
        return true;
    };
    if (fn == "field_eq" || fn == "field_ne" || fn == "field_ge" ||
        fn == "field_le" || fn == "field_gt" || fn == "field_lt" || fn == "field_bit_and") {
        std::string k, v;
        if (!split2(k, v)) return false;
        std::string_view op = "==";
        if (fn == "field_ne") op = "!=";
        else if (fn == "field_ge") op = ">=";
        else if (fn == "field_le") op = "<=";
        else if (fn == "field_gt") op = ">";
        else if (fn == "field_lt") op = "<";
        else if (fn == "field_bit_and") op = "&";
        return eval_field_cmp(ctx, node_id, std::move(k), op, std::move(v));
    }
    if (fn == "has_trait") {
        const auto* td = ctx.profile.find_type(gn.type_name);
        if (!td) return false;
        return std::find(td->traits.begin(), td->traits.end(), args) != td->traits.end();
    }
    if (fn == "type_is") {
        return gn.type_name == args;
    }
    return true;
}

bool eval_guard_and(const RuleContext& ctx, u32 node_id, const std::string& clause) {
    size_t pos = 0;
    while (pos < clause.size()) {
        size_t amp = clause.find("&&", pos);
        std::string part = (amp == std::string::npos) ? clause.substr(pos) : clause.substr(pos, amp - pos);
        if (!eval_single_guard(ctx, node_id, part)) return false;
        if (amp == std::string::npos) break;
        pos = amp + 2;
    }
    return true;
}

bool eval_guard(const RuleContext& ctx, u32 node_id, const std::string& guard) {
    if (guard.empty()) return true;
    size_t pos = 0;
    while (pos < guard.size()) {
        size_t bar = guard.find("||", pos);
        std::string clause = (bar == std::string::npos) ? guard.substr(pos) : guard.substr(pos, bar - pos);
        if (eval_guard_and(ctx, node_id, clause)) return true;
        if (bar == std::string::npos) break;
        pos = bar + 2;
    }
    return false;
}

struct IterItem {
    std::string name;
    std::string type;
    std::string dir;
};

profile::RuleStage to_profile_stage(Stage st) {
    switch (st) {
        case Stage::R1_Normalize: return profile::RuleStage::R1;
        case Stage::R2_Preview: return profile::RuleStage::R2;
        case Stage::R3_Expand: return profile::RuleStage::R3;
        case Stage::R4_Lower: return profile::RuleStage::R4;
    }
    return profile::RuleStage::R3;
}

std::string eval_compiled_template(const RuleContext& ctx, u32 node_id,
                                   const CompiledTemplate& tpl, const IterItem* item = nullptr) {
    if (tpl.parts.empty()) return {};
    if (!tpl.has_dynamic && tpl.parts.size() == 1) return tpl.parts[0].text;
    const auto& gn = ctx.graph.nodes[node_id];
    std::string out;
    for (const auto& p : tpl.parts) {
        switch (p.kind) {
            case TplPartKind::Literal: out += p.text; break;
            case TplPartKind::HostName: out += gn.name; break;
            case TplPartKind::HostType: out += gn.type_name; break;
            case TplPartKind::HostPath: out += gn.canonical_path; break;
            case TplPartKind::ItemName: if (item) out += item->name; break;
            case TplPartKind::ItemType: if (item) out += item->type; break;
            case TplPartKind::ItemDir: if (item) out += item->dir; break;
            case TplPartKind::HostField:
                if (auto fv = find_direct_field_value(ctx, node_id, p.text)) out += *fv;
                break;
        }
    }
    return out;
}

std::string field_dir_str(profile::FieldDir d) {
    switch (d) {
        case profile::FieldDir::In: return "in";
        case profile::FieldDir::Out: return "out";
        case profile::FieldDir::InOut: return "inout";
        case profile::FieldDir::None: return "none";
    }
    return "none";
}

bool match_compiled_filter(const IterItem& it, ExpandFilterField field, const std::string& val) {
    switch (field) {
        case ExpandFilterField::None: return true;
        case ExpandFilterField::Dir: return it.dir == val;
        case ExpandFilterField::Type: return it.type == val;
        case ExpandFilterField::Name: return it.name == val;
    }
    return true;
}

std::vector<IterItem> collect_each_items_compiled(const RuleContext& ctx, u32 node_id,
                                                  ExpandEachKind each) {
    std::vector<IterItem> out;
    const auto& gn = ctx.graph.nodes[node_id];
    if (each == ExpandEachKind::Fields) {
        for (const auto& f : ctx.profile.resolve_fields(gn.type_name)) {
            out.push_back(IterItem{f.name, f.type, field_dir_str(f.dir)});
        }
    } else if (each == ExpandEachKind::Incoming) {
        for (const auto* e : ctx.incoming_edges(node_id)) {
            if (e->from_node != 0) {
                const auto& fn = ctx.graph.nodes[e->from_node];
                out.push_back(IterItem{fn.name, fn.type_name, "in"});
            }
        }
    } else if (each == ExpandEachKind::Outgoing) {
        for (const auto* e : ctx.outgoing_edges(node_id)) {
            if (e->to_node != 0) {
                const auto& tn = ctx.graph.nodes[e->to_node];
                out.push_back(IterItem{tn.name, tn.type_name, "out"});
            }
        }
    }
    return out;
}

// Check if rule `rule_id` already participated in deriving `node_id` -> expansion cycle!
bool would_form_expansion_cycle(const RuleContext& ctx, u32 node_id, const std::string& rule_id) {
    auto it = ctx.node_provenance.find(node_id);
    if (it == ctx.node_provenance.end()) return false;
    if (it->second.rule_id == rule_id) return true;
    return std::find(it->second.chain.begin(), it->second.chain.end(), rule_id) != it->second.chain.end();
}

// Execute precompiled declarative Profile rules for `stage` over nodes in `[start_idx, end_idx)`.
// Returns number of newly synthesized nodes/actions (for fixpoint detection).
size_t run_compiled_rules_range(RuleContext& ctx, Stage stage,
                                const CompiledRuleProgram& prog,
                                size_t start_idx, size_t end_idx,
                                std::unordered_set<std::string>& fired_pairs) {
    size_t emitted = 0;
    for (const auto& cr : prog.rules) {
        const profile::RuleDef* rd = cr.def;
        for (size_t i = start_idx; i < end_idx; ++i) {
            u32 nid = ctx.graph.nodes[i].id;
            if (ctx.is_replaced(nid)) continue;
            if (!node_matches_pattern(ctx, nid, rd->match)) continue;
            if (!eval_guard(ctx, nid, rd->guard)) continue;

            std::string fire_key = std::to_string(nid) + ":" + rd->id;
            if (!fired_pairs.insert(fire_key).second) continue;

            if (stage == Stage::R3_Expand && would_form_expansion_cycle(ctx, nid, rd->id)) {
                ctx.diags.push_back(RuleDiag{
                    "E0402", rd->id, ctx.graph.nodes[nid].canonical_path,
                    "expansion cycle detected: rule `" + rd->id + "` re-triggered on its own derived node"});
                continue;
            }

            if (!rd->diagnostic.empty()) {
                ctx.diags.push_back(RuleDiag{
                    "W2001", rd->id, ctx.graph.nodes[nid].canonical_path,
                    eval_compiled_template(ctx, nid, cr.diagnostic_tpl)});
            }

            std::unordered_map<std::string, u32> local_nodes;
            local_nodes["."] = nid;  // keyword-free current host reference

            auto exec_one = [&](u32 op_index, const CompiledExpandOp& op, const IterItem* item) {
                switch (op.kind) {
                    case ExpandOpKind::DerivePort: {
                        std::string aname = eval_compiled_template(ctx, nid, op.name, item);
                        std::string atype = eval_compiled_template(ctx, nid, op.type, item);
                        ctx.emit_preview_port(nid, rd->id, aname, atype, op.dir);
                        auto& port = ctx.preview_ports.at(nid).back();
                        port.emit_index = op_index;
                        if (item) port.source_item = item->name;
                        ++emitted;
                        break;
                    }
                    case ExpandOpKind::DeriveFieldsFrom: {
                        std::string target_type = op.source;
                        if (auto fv = find_direct_field_value(ctx, nid, op.source)) target_type = *fv;
                        for (const auto& f : ctx.profile.resolve_fields(target_type)) {
                            ctx.emit_preview_port(nid, rd->id, f.name, f.type, op.dir);
                            auto& port = ctx.preview_ports.at(nid).back();
                            port.emit_index = op_index;
                            port.source_item = f.name;
                            ++emitted;
                        }
                        break;
                    }
                    case ExpandOpKind::EmitNode: {
                        std::string aname = eval_compiled_template(ctx, nid, op.name, item);
                        std::string atype = eval_compiled_template(ctx, nid, op.type, item);
                        u32 did = ctx.emit_derived_node(nid, rd->id, stage, aname, atype);
                        local_nodes[aname] = did;
                        if (op.raw_name != aname) local_nodes[op.raw_name] = did;
                        ++emitted;
                        break;
                    }
                    case ExpandOpKind::EmitEdge: {
                        std::string fk = eval_compiled_template(ctx, nid, op.from, item);
                        std::string tk = eval_compiled_template(ctx, nid, op.to, item);
                        auto it_f = local_nodes.find(fk);
                        auto it_t = local_nodes.find(tk);
                        if (it_f != local_nodes.end() && it_t != local_nodes.end()) {
                            ctx.emit_derived_edge(nid, rd->id, stage, it_f->second, it_t->second,
                                                  op.edge_kind);
                            ++emitted;
                        }
                        break;
                    }
                    case ExpandOpKind::RewireIn: {
                        std::string tk = eval_compiled_template(ctx, nid, op.to, item);
                        if (auto it_t = local_nodes.find(tk); it_t != local_nodes.end()) {
                            ctx.rewire_incoming(nid, it_t->second);
                            ++emitted;
                        }
                        break;
                    }
                    case ExpandOpKind::RewireOut: {
                        std::string fk = eval_compiled_template(ctx, nid, op.from, item);
                        if (auto it_f = local_nodes.find(fk); it_f != local_nodes.end()) {
                            ctx.rewire_outgoing(nid, it_f->second);
                            ++emitted;
                        }
                        break;
                    }
                    case ExpandOpKind::ReplaceSelf:
                        ctx.mark_replaced(nid);
                        ++emitted;
                        break;
                    case ExpandOpKind::Diagnostic:
                        if (!op.message.parts.empty()) {
                            ctx.diags.push_back(RuleDiag{
                                "W2001", rd->id, ctx.graph.nodes[nid].canonical_path,
                                eval_compiled_template(ctx, nid, op.message, item)});
                        }
                        break;
                    case ExpandOpKind::Unknown:
                        break;
                }
            };

            for (u32 op_index = 0; op_index < cr.ops.size(); ++op_index) {
                const auto& op = cr.ops[op_index];
                if (op.each == ExpandEachKind::PinRows || op.each == ExpandEachKind::InputRows ||
                    op.each == ExpandEachKind::OutputRows) {
                    for (const auto& row : cr.pin_rows) {
                        if (op.each == ExpandEachKind::InputRows && row.direction == profile::FieldDir::Out) continue;
                        if (op.each == ExpandEachKind::OutputRows && row.direction == profile::FieldDir::In) continue;
                        IterItem item{row.name, row.type, field_dir_str(row.direction)};
                        if (match_compiled_filter(item, op.filter_field, op.filter_value)) exec_one(op_index, op, &item);
                    }
                } else if (op.each != ExpandEachKind::None) {
                    for (const auto& it : collect_each_items_compiled(ctx, nid, op.each)) {
                        if (match_compiled_filter(it, op.filter_field, op.filter_value)) {
                            exec_one(op_index, op, &it);
                        }
                    }
                } else {
                    exec_one(op_index, op, nullptr);
                }
            }
        }
    }
    return emitted;
}

}  // namespace

RuleContext RuleRegistry::run(const Model& m,
                              const profile::ProfileIndex& prof,
                              const sema::SemaResult& sema,
                              Stage max_stage,
                              u32 max_expand_rounds) const {
    const CompiledRuleSet compiled = CompiledRuleSet::compile(prof);
    return run_with_compiled(m, prof, sema, compiled, max_stage, max_expand_rounds);
}

RuleContext RuleRegistry::run_with_compiled(const Model& m,
                                            const profile::ProfileIndex& prof,
                                            const sema::SemaResult& sema,
                                            const CompiledRuleSet& precompiled,
                                            Stage max_stage,
                                            u32 max_expand_rounds) const {
    RuleContext ctx{m, prof, sema, sema.graph, {}, {}, {}, {}, {}, {}, {}, false};
    std::unordered_set<std::string> fired_pairs;

    const Stage stages[] = {
        Stage::R1_Normalize,
        Stage::R2_Preview,
        Stage::R3_Expand,
        Stage::R4_Lower,
    };

    for (Stage st : stages) {
        if (static_cast<u8>(st) > static_cast<u8>(max_stage)) break;

        const CompiledRuleProgram& prog = precompiled.for_stage(to_profile_stage(st));

        if (st == Stage::R3_Expand) {
            // Fixpoint iteration for nested high-level expansion, with strict cycle & depth guard
            size_t scan_from = 1;
            u32 round = 0;
            while (round < max_expand_rounds) {
                size_t before_nodes = ctx.graph.nodes.size();
                size_t emitted =
                    run_compiled_rules_range(ctx, st, prog, scan_from, before_nodes, fired_pairs);
                for (const auto& pass : passes_) {
                    if (pass->stage() == st) pass->run(ctx);
                }
                if (ctx.has_errors()) break;
                size_t after_nodes = ctx.graph.nodes.size();
                if (after_nodes == before_nodes || emitted == 0) break;
                scan_from = before_nodes;
                ++round;
            }
            if (round >= max_expand_rounds && !ctx.has_errors()) {
                ctx.diags.push_back(RuleDiag{
                    "E0402", "rules.fixpoint", "",
                    "expansion exceeded max_expand_rounds (" + std::to_string(max_expand_rounds) + ")"});
            }
        } else {
            run_compiled_rules_range(ctx, st, prog, 1, ctx.graph.nodes.size(), fired_pairs);
            for (const auto& pass : passes_) {
                if (pass->stage() == st) pass->run(ctx);
            }
        }
    }

    return ctx;
}

// ---------------------------------------------------------------------------
// Export Lowered Graph + Provenance back to a standard L0 Model
// ---------------------------------------------------------------------------

Model export_lowered_model(const RuleContext& ctx, bool provenance) {
    Model out;
    auto make_simple_ref = [&](std::string_view name, RefScope scope = RefScope::None, bool quoted = false) -> u32 {
        PartRec pr;
        pr.sep = PartSep::First;
        pr.quoted = quoted;
        pr.name = out.intern_string(name);
        u32 pid = out.add_part(pr);
        auto [off, cnt] = out.push_chld({pid});
        RefRec rr;
        rr.scope = scope;
        rr.parts_off = off;
        rr.parts_cnt = cnt;
        return out.add_ref(rr);
    };

    auto make_kv_entry = [&](std::string_view k, std::string_view v) -> u32 {
        ValueRec vr;
        vr.kind = ValueKind::String;
        vr.payload = out.intern_string(v);
        TailRec tr;
        tr.kind = TailKind::Bind;
        tr.a = out.add_value(vr);
        EntryRec er;
        er.head = make_simple_ref(k);
        er.tail = out.add_tail(tr);
        return out.add_entry(er);
    };

    if (ctx.model.package_ref != kNullId) {
        out.package_ref = out.clone_ref_from(ctx.model, ctx.model.package_ref);
    }

    // Export all active (non-replaced) nodes with #[Provenance] for derived nodes
    for (u32 nid = 1; nid < ctx.graph.nodes.size(); ++nid) {
        if (ctx.is_replaced(nid)) continue;
        const auto& gn = ctx.graph.nodes[nid];
        std::vector<u32> mids;
        if (gn.entry_id && !ctx.node_provenance.contains(nid)) {
            const auto& entry = ctx.model.entries[gn.entry_id];
            for (u32 mid : ctx.model.expanded_mounts(entry.mounts_off, entry.mounts_cnt)) {
                const auto& mount = ctx.model.mounts[mid];
                if (!provenance && !mount.is_ref && ctx.model.format_ref(mount.path) == "Provenance") continue;
                mids.push_back(out.clone_mount_from(ctx.model, mid));
            }
        }
        if (auto pit = ctx.node_provenance.find(nid); provenance && pit != ctx.node_provenance.end()) {
            std::vector<u32> bag_entries = {
                make_kv_entry("rule", pit->second.rule_id),
                make_kv_entry("origin", pit->second.origin_path),
            };
            auto [boff, bcnt] = out.push_chld(bag_entries);
            ContainerRec bag;
            bag.kind = ContainerKind::Brace;
            bag.role = ContainerRole::Bag;
            bag.entries_off = boff;
            bag.entries_cnt = bcnt;
            MountRec mr;
            mr.is_ref = false;
            mr.payload_kind = MountPayloadKind::Container;
            mr.path = make_simple_ref("Provenance");
            mr.payload = out.add_container(bag);
            mids.push_back(out.add_mount(mr));
        }
        auto [moff, mcnt] = out.push_chld(mids);

        // Build body block with outgoing edges
        std::vector<u32> body_entries;
        for (const auto* edge : ctx.outgoing_edges(nid)) {
            if (edge->kind == sema::EdgeKind::Decorate) continue;
            if (edge->to_node != 0 && ctx.is_replaced(edge->to_node)) continue;
            EntryRec ee;
            TailRec et;
            et.kind = TailKind::Out;
            u32 tgt_ref = make_simple_ref(edge->to_path, RefScope::None, true);
            auto [toff, tcnt] = out.push_chld({tgt_ref});
            et.a = toff;
            et.b = tcnt;
            ee.tail = out.add_tail(et);
            body_entries.push_back(out.add_entry(ee));
        }

        EntryRec er;
        er.head = make_simple_ref(gn.canonical_path, RefScope::None, true);
        er.mounts_off = moff;
        er.mounts_cnt = mcnt;

        u32 type_id = kNullId;
        if (!gn.type_name.empty()) {
            TypeRec tr;
            tr.kind = TypeKind::Named;
            tr.a = make_simple_ref(gn.type_name);
            type_id = out.add_type(tr);
        }

        u32 init_tail = kNullId;
        // Constant bindings survive graph lowering, including folded project evals.
        if (body_entries.empty() && !ctx.node_provenance.contains(nid)) {
            const auto value = ctx.model.value_of_entry(gn.entry_id);
            if (value && ctx.model.values[value].kind != ValueKind::Container &&
                ctx.model.tails[ctx.model.initializer_of(ctx.model.entries[gn.entry_id])].kind == TailKind::Bind)
                init_tail = out.add_tail(TailRec{TailKind::Bind, out.clone_value_from(ctx.model, value)});
        }
        if (!body_entries.empty()) {
            auto [eoff, ecnt] = out.push_chld(body_entries);
            ContainerRec blk;
            blk.kind = ContainerKind::Bracket;
            blk.role = ContainerRole::List;
            blk.entries_off = eoff;
            blk.entries_cnt = ecnt;
            ValueRec bv;
            bv.kind = ValueKind::Container;
            bv.payload = out.add_container(blk);
            TailRec bt;
            bt.kind = TailKind::Bind;
            bt.a = out.add_value(bv);
            init_tail = out.add_tail(bt);
        }

        if (type_id != kNullId) {
            TailRec tt;
            tt.kind = TailKind::Typed;
            tt.a = type_id;
            tt.b = init_tail;
            er.tail = out.add_tail(tt);
        } else {
            er.tail = init_tail;
        }
        out.root_entries.push_back(out.add_entry(er));
    }
    return out;
}

}  // namespace vsl::rules
