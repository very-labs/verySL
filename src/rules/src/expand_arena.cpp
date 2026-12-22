#include "vsl/rules/expand_arena.hpp"
#include "vsl/rules/command_stream.hpp"

#include <algorithm>
#include <bit>
#include <cctype>
#include <stdexcept>

namespace vsl::rules {

namespace {

std::string trim_copy(std::string_view sv) {
    size_t a = 0;
    size_t b = sv.size();
    while (a < b && std::isspace(static_cast<unsigned char>(sv[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(sv[b - 1]))) --b;
    return std::string(sv.substr(a, b - a));
}

sema::EdgeKind parse_edge_kind_compiled(std::string_view s) {
    if (s == "in") return sema::EdgeKind::DataIn;
    if (s == "inout") return sema::EdgeKind::InOut;
    return sema::EdgeKind::FlowOut;
}

u32 make_simple_ref(Model& m, std::string_view name, RefScope scope = RefScope::None) {
    RefRec rr;
    rr.scope = scope;
    std::vector<u32> pids;
    size_t pos = 0;
    if (scope == RefScope::Abs && !name.empty() && name[0] == '/') pos = 1;
    bool first = true;
    while (pos <= name.size()) {
        const size_t slash = name.find('/', pos);
        const std::string_view seg =
            (slash == std::string_view::npos) ? name.substr(pos) : name.substr(pos, slash - pos);
        if (!seg.empty()) {
            PartRec pr;
            pr.sep = first ? PartSep::First : PartSep::Slash;
            pr.name = m.intern_string(seg);
            pr.ordinal = kNoOrdinal;
            pids.push_back(m.add_part(pr));
            first = false;
        }
        if (slash == std::string_view::npos) break;
        pos = slash + 1;
    }
    auto [off, cnt] = m.push_chld(pids);
    rr.parts_off = off;
    rr.parts_cnt = cnt;
    return m.add_ref(rr);
}

}  // namespace

// ---------------------------------------------------------------------------
// ExpandBumpArena
// ---------------------------------------------------------------------------

void* ExpandBumpArena::alloc_bytes(size_t size, size_t align) {
    if (size == 0u) size = 1u;
    const size_t a = std::bit_ceil(std::max<size_t>(1u, align));
    if (a == 0u || size > SIZE_MAX - a) {
        throw std::bad_alloc();
    }

    auto try_alloc_in = [&](Chunk& c) -> void* {
        const auto base_addr = reinterpret_cast<std::uintptr_t>(c.data.get());
        const auto cur_addr = base_addr + c.used;
        const auto aligned_addr =
            (cur_addr + static_cast<std::uintptr_t>(a - 1u)) & ~static_cast<std::uintptr_t>(a - 1u);
        const size_t aligned_off = static_cast<size_t>(aligned_addr - base_addr);
        if (aligned_off <= c.capacity && size <= c.capacity - aligned_off) {
            c.used = aligned_off + size;
            total_used_bytes_ += size;
            return c.data.get() + aligned_off;
        }
        return nullptr;
    };

    if (active_chunk_ < chunks_.size()) {
        if (void* p = try_alloc_in(chunks_[active_chunk_])) return p;
    }

    const size_t need = std::max(chunk_bytes_, size + a);
    if (active_chunk_ + 1u < chunks_.size() && chunks_[active_chunk_ + 1u].capacity >= need) {
        ++active_chunk_;
        chunks_[active_chunk_].used = 0u;
    } else {
        Chunk nc;
        nc.data = std::make_unique<u8[]>(need);
        nc.capacity = need;
        nc.used = 0u;
        chunks_.push_back(std::move(nc));
        active_chunk_ = chunks_.size() - 1u;
    }

    void* p = try_alloc_in(chunks_[active_chunk_]);
    if (!p) throw std::bad_alloc();
    return p;
}

std::string_view ExpandBumpArena::copy_string(std::string_view s) {
    char* dst = static_cast<char*>(alloc_bytes(s.size() + 1u, 1u));
    if (!s.empty()) std::memcpy(dst, s.data(), s.size());
    dst[s.size()] = '\0';
    return std::string_view(dst, s.size());
}

void ExpandBumpArena::reset(bool release_extra_slabs) noexcept {
    if (release_extra_slabs && chunks_.size() > 1u) {
        chunks_.resize(1u);
    }
    for (Chunk& c : chunks_) c.used = 0u;
    active_chunk_ = 0u;
    total_used_bytes_ = 0u;
}

// ---------------------------------------------------------------------------
// ExpandGraphPool
// ---------------------------------------------------------------------------

u32 ExpandGraphPool::fnv1a_32(std::string_view s) noexcept {
    u32 h = 2166136261u;
    for (unsigned char c : s) {
        h ^= c;
        h *= 16777619u;
    }
    return h;
}

void ExpandGraphPool::reset(bool release_extra_slabs) {
    arena_.reset(release_extra_slabs);
    strings_.clear();
    str_buckets_.clear();
    nodes_.clear();
    node_buckets_.clear();
    edges_.clear();
}

void ExpandGraphPool::rebuild_str_index(size_t new_cap) {
    str_buckets_.assign(new_cap, 0u);
    const size_t mask = new_cap - 1u;
    for (u32 i = 0; i < strings_.size(); ++i) {
        size_t slot = strings_[i].hash & mask;
        while (str_buckets_[slot] != 0u) slot = (slot + 1u) & mask;
        str_buckets_[slot] = i + 1u;
    }
}

void ExpandGraphPool::rebuild_node_index(size_t new_cap) {
    node_buckets_.assign(new_cap, 0u);
    const size_t mask = new_cap - 1u;
    for (u32 i = 0; i < nodes_.size(); ++i) {
        if (nodes_[i].name == kPoolInvalidId) continue;
        size_t slot = strings_[nodes_[i].name].hash & mask;
        while (node_buckets_[slot] != 0u) {
            const u32 existing = node_buckets_[slot] - 1u;
            if (nodes_[existing].name == nodes_[i].name) break;  // overwrite with latest node id
            slot = (slot + 1u) & mask;
        }
        node_buckets_[slot] = i + 1u;
    }
}

PoolStrId ExpandGraphPool::intern(std::string_view s) {
    if (str_buckets_.empty()) {
        rebuild_str_index(256u);
    } else if ((strings_.size() + 1u) * 10u >= str_buckets_.size() * 7u) {
        rebuild_str_index(str_buckets_.size() * 2u);
    }
    const u32 h = fnv1a_32(s);
    const size_t mask = str_buckets_.size() - 1u;
    size_t slot = h & mask;
    while (str_buckets_[slot] != 0u) {
        const u32 idx = str_buckets_[slot] - 1u;
        if (strings_[idx].hash == h && strings_[idx].view == s) return idx;
        slot = (slot + 1u) & mask;
    }
    const u32 id = static_cast<u32>(strings_.size());
    strings_.push_back(StrEntry{arena_.copy_string(s), h});
    str_buckets_[slot] = id + 1u;
    return id;
}

std::string_view ExpandGraphPool::str(PoolStrId id) const noexcept {
    return (id < strings_.size()) ? strings_[id].view : std::string_view{};
}

PoolNodeId ExpandGraphPool::add_node(std::string_view name,
                                     std::string_view type_name,
                                     std::string_view origin_path,
                                     std::string_view rule_id) {
    Node n;
    n.name = intern(name);
    n.type_name = intern(type_name);
    if (!origin_path.empty()) n.origin_path = intern(origin_path);
    if (!rule_id.empty()) n.rule_id = intern(rule_id);

    const PoolNodeId id = static_cast<PoolNodeId>(nodes_.size());
    nodes_.push_back(n);

    if (node_buckets_.empty()) {
        rebuild_node_index(128u);
    } else if ((nodes_.size() + 1u) * 10u >= node_buckets_.size() * 7u) {
        rebuild_node_index(node_buckets_.size() * 2u);
    } else {
        const size_t mask = node_buckets_.size() - 1u;
        size_t slot = strings_[n.name].hash & mask;
        while (node_buckets_[slot] != 0u) {
            const u32 existing = node_buckets_[slot] - 1u;
            if (nodes_[existing].name == n.name) {
                node_buckets_[slot] = id + 1u;
                return id;
            }
            slot = (slot + 1u) & mask;
        }
        node_buckets_[slot] = id + 1u;
    }
    return id;
}

PoolNodeId ExpandGraphPool::find_node(std::string_view name) const noexcept {
    if (node_buckets_.empty()) return kPoolInvalidId;
    const u32 h = fnv1a_32(name);
    const size_t mask = node_buckets_.size() - 1u;
    size_t slot = h & mask;
    while (node_buckets_[slot] != 0u) {
        const u32 id = node_buckets_[slot] - 1u;
        const PoolStrId sid = nodes_[id].name;
        if (sid < strings_.size() && strings_[sid].hash == h && strings_[sid].view == name) {
            return id;
        }
        slot = (slot + 1u) & mask;
    }
    return kPoolInvalidId;
}

void ExpandGraphPool::mark_replaced(PoolNodeId id) noexcept {
    if (id < nodes_.size()) nodes_[id].replaced = 1u;
}

void ExpandGraphPool::add_edge(PoolNodeId from, PoolNodeId to, sema::EdgeKind kind) {
    if (from < nodes_.size() && to < nodes_.size()) {
        edges_.push_back(Edge{from, to, kind});
    }
}

void ExpandGraphPool::emit_to_model(Model& out, std::string_view package_path) const {
    if (out.package_ref == kNullId && !package_path.empty()) {
        out.package_ref = make_simple_ref(out, package_path, RefScope::Abs);
    }

    // Pre-index outgoing FlowOut, incoming DataIn, and InOut edges per active node (deduplicated).
    std::vector<std::vector<PoolNodeId>> out_targets(nodes_.size());
    std::vector<std::vector<PoolNodeId>> in_sources(nodes_.size());
    std::vector<std::vector<PoolNodeId>> inout_peers(nodes_.size());

    auto push_unique = [](std::vector<PoolNodeId>& vec, PoolNodeId id) {
        if (std::find(vec.begin(), vec.end(), id) == vec.end()) vec.push_back(id);
    };

    for (const auto& e : edges_) {
        if (e.from >= nodes_.size() || e.to >= nodes_.size()) continue;
        if (nodes_[e.from].replaced || nodes_[e.to].replaced) continue;
        if (e.kind == sema::EdgeKind::FlowOut) {
            push_unique(out_targets[e.from], e.to);
        } else if (e.kind == sema::EdgeKind::DataIn) {
            push_unique(in_sources[e.to], e.from);
        } else if (e.kind == sema::EdgeKind::InOut) {
            push_unique(inout_peers[e.from], e.to);
        }
    }

    for (PoolNodeId nid = 0; nid < nodes_.size(); ++nid) {
        const Node& n = nodes_[nid];
        if (n.replaced) continue;

        const u32 eid = out.reserve_entry();
        out.entries[eid].head = make_simple_ref(out, str(n.name), RefScope::None);

        std::vector<u32> links;
        auto add_link = [&](TailRec tail) {
            EntryRec edge;
            edge.tail = out.add_tail(tail);
            links.push_back(out.add_entry(edge));
        };
        if (!out_targets[nid].empty()) {
            std::vector<u32> tref_ids;
            tref_ids.reserve(out_targets[nid].size());
            for (PoolNodeId dst : out_targets[nid]) {
                tref_ids.push_back(make_simple_ref(out, str(nodes_[dst].name), RefScope::None));
            }
            auto [toff, tcnt] = out.push_chld(tref_ids);
            TailRec ot;
            ot.kind = TailKind::Out;
            ot.a = toff;
            ot.b = tcnt;
            add_link(ot);
        }
        for (PoolNodeId src_id : in_sources[nid]) {
            ValueRec vr;
            vr.kind = ValueKind::Ref;
            vr.payload = make_simple_ref(out, str(nodes_[src_id].name));
            add_link(TailRec{TailKind::In, out.add_value(vr)});
        }
        for (PoolNodeId peer_id : inout_peers[nid]) {
            add_link(TailRec{TailKind::InOut, make_simple_ref(out, str(nodes_[peer_id].name))});
        }
        u32 init_tail = kNullId;
        if (!links.empty()) {
            auto [off, count] = out.push_chld(links);
            ContainerRec list;
            list.kind = ContainerKind::Bracket;
            list.role = ContainerRole::List;
            list.entries_off = off;
            list.entries_cnt = count;
            ValueRec value;
            value.kind = ValueKind::Container;
            value.payload = out.add_container(list);
            init_tail = out.add_tail(TailRec{TailKind::Bind, out.add_value(value)});
        }

        const std::string_view tname = str(n.type_name);
        if (!tname.empty()) {
            TypeRec tr;
            tr.kind = TypeKind::Named;
            tr.a = make_simple_ref(out, tname, RefScope::None);
            const u32 type_id = out.add_type(tr);
            TailRec tt;
            tt.kind = TailKind::Typed;
            tt.a = type_id;
            tt.b = init_tail;
            out.entries[eid].tail = out.add_tail(tt);
        } else {
            out.entries[eid].tail = init_tail;
        }

        out.root_entries.push_back(eid);
    }
}

void ExpandGraphPool::emit_to_command_stream(CommandStreamWriter& out) const {
    for (PoolNodeId nid = 0; nid < nodes_.size(); ++nid) {
        const Node& n = nodes_[nid];
        if (n.replaced) continue;
        out.emit_node(nid, str(n.name), str(n.type_name), str(n.origin_path), str(n.rule_id));
    }
    for (const auto& e : edges_) {
        if (e.from >= nodes_.size() || e.to >= nodes_.size()) continue;
        if (nodes_[e.from].replaced || nodes_[e.to].replaced) continue;
        out.emit_edge(e.from, e.to, e.kind);
    }
}

// ---------------------------------------------------------------------------
// CompiledRuleProgram
// ---------------------------------------------------------------------------

CompiledTemplate CompiledRuleProgram::compile_template(std::string_view tpl) {
    CompiledTemplate out;
    size_t i = 0;
    std::string lit;
    auto flush_lit = [&]() {
        if (!lit.empty()) {
            out.parts.push_back(CompiledTplPart{TplPartKind::Literal, std::move(lit)});
            lit.clear();
        }
    };

    while (i < tpl.size()) {
        if (tpl[i] == '$' && i + 1 < tpl.size() && tpl[i + 1] == '{') {
            const size_t close = tpl.find('}', i + 2);
            if (close != std::string_view::npos) {
                flush_lit();
                out.has_dynamic = true;
                const std::string_view expr = tpl.substr(i + 2, close - (i + 2));
                if (expr == ".name") {
                    out.parts.push_back({TplPartKind::HostName, {}});
                } else if (expr == ".type") {
                    out.parts.push_back({TplPartKind::HostType, {}});
                } else if (expr == ".path") {
                    out.parts.push_back({TplPartKind::HostPath, {}});
                } else if (expr == ".item.name") {
                    out.parts.push_back({TplPartKind::ItemName, {}});
                } else if (expr == ".item.type") {
                    out.parts.push_back({TplPartKind::ItemType, {}});
                } else if (expr == ".item.dir") {
                    out.parts.push_back({TplPartKind::ItemDir, {}});
                } else if (!expr.empty() && expr[0] == '.') {
                    out.parts.push_back({TplPartKind::HostField, std::string(expr.substr(1))});
                }
                i = close + 1;
                continue;
            }
        }
        lit.push_back(tpl[i++]);
    }
    flush_lit();
    return out;
}

CompiledRuleProgram CompiledRuleProgram::compile_stage(const profile::ProfileIndex& prof,
                                                       profile::RuleStage stage) {
    std::vector<const profile::RuleDef*> matched;
    for (const auto& [qn, rd] : prof.rules) {
        const bool match = (rd.stage == stage) ||
                           (stage == profile::RuleStage::R1 && rd.stage == profile::RuleStage::Check);
        if (match) matched.push_back(&rd);
    }
    std::sort(matched.begin(), matched.end(),
              [](const auto* a, const auto* b) { return a->qname < b->qname; });

    CompiledRuleProgram prog;
    prog.rules.reserve(matched.size());
    for (const auto* rd : matched) {
        CompiledRule cr;
        cr.def = rd;
        if (!rd->diagnostic.empty()) {
            cr.diagnostic_tpl = compile_template(rd->diagnostic);
        }
        cr.ops.reserve(rd->emits.size());
        for (const auto& act : rd->emits) {
            CompiledExpandOp op;
            if (act.kind == "derive_port") op.kind = ExpandOpKind::DerivePort;
            else if (act.kind == "derive_fields_from") op.kind = ExpandOpKind::DeriveFieldsFrom;
            else if (act.kind == "emit_node") op.kind = ExpandOpKind::EmitNode;
            else if (act.kind == "emit_edge") op.kind = ExpandOpKind::EmitEdge;
            else if (act.kind == "rewire_in") op.kind = ExpandOpKind::RewireIn;
            else if (act.kind == "rewire_out") op.kind = ExpandOpKind::RewireOut;
            else if (act.kind == "replace_self" || act.kind == "replace") {
                op.kind = ExpandOpKind::ReplaceSelf;
            } else if (act.kind == "diagnostic") {
                op.kind = ExpandOpKind::Diagnostic;
            }

            if (act.each.empty()) op.each = ExpandEachKind::None;
            else if (act.each == "fields") op.each = ExpandEachKind::Fields;
            else if (act.each == "incoming") op.each = ExpandEachKind::Incoming;
            else if (act.each == "outgoing") op.each = ExpandEachKind::Outgoing;
            else if (act.each == "pin_rows") op.each = ExpandEachKind::PinRows;
            else if (act.each == "input_rows") op.each = ExpandEachKind::InputRows;
            else if (act.each == "output_rows") op.each = ExpandEachKind::OutputRows;
            else op.each = ExpandEachKind::Unknown;

            if (!act.filter.empty()) {
                const size_t eq = act.filter.find("==");
                if (eq != std::string::npos) {
                    const std::string k = trim_copy(std::string_view(act.filter).substr(0, eq));
                    op.filter_value = trim_copy(std::string_view(act.filter).substr(eq + 2));
                    if (k == "dir") op.filter_field = ExpandFilterField::Dir;
                    else if (k == "type") op.filter_field = ExpandFilterField::Type;
                    else if (k == "name") op.filter_field = ExpandFilterField::Name;
                }
            }

            op.name = compile_template(act.name);
            op.type = compile_template(act.type);
            op.from = compile_template(act.from);
            op.to = compile_template(act.to);
            op.message = compile_template(act.message);
            op.raw_name = act.name;
            op.source = act.source;
            op.dir = act.dir;
            op.edge_kind = parse_edge_kind_compiled(act.edge_kind);
            cr.ops.push_back(std::move(op));
        }
        prog.rules.push_back(std::move(cr));
    }
    return prog;
}

CompiledRuleSet CompiledRuleSet::compile(const profile::ProfileIndex& prof) {
    CompiledRuleSet set;
    set.r1 = CompiledRuleProgram::compile_stage(prof, profile::RuleStage::R1);
    set.r2 = CompiledRuleProgram::compile_stage(prof, profile::RuleStage::R2);
    set.r3 = CompiledRuleProgram::compile_stage(prof, profile::RuleStage::R3);
    set.r4 = CompiledRuleProgram::compile_stage(prof, profile::RuleStage::R4);
    return set;
}

const CompiledRuleProgram& CompiledRuleSet::for_stage(profile::RuleStage st) const noexcept {
    switch (st) {
        case profile::RuleStage::Check:
        case profile::RuleStage::R1: return r1;
        case profile::RuleStage::R2: return r2;
        case profile::RuleStage::R3: return r3;
        case profile::RuleStage::R4: return r4;
    }
    return r1;
}

}  // namespace vsl::rules
