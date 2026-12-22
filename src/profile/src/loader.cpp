#include "vsl/profile/profile.hpp"

#include <algorithm>
#include <unordered_set>

namespace vsl::profile {

namespace {

std::string strip_leading_dot(std::string s) {
    if (!s.empty() && s[0] == '.') return s.substr(1);
    return s;
}

std::string value_as_string(const Model& m, u32 vid) {
    if (vid == kNullId) return {};
    const auto& v = m.values[vid];
    if (v.kind == ValueKind::String) return std::string(m.str(static_cast<u32>(v.payload)));
    if (v.kind == ValueKind::Ref) return m.format_ref(static_cast<u32>(v.payload));
    if (v.kind == ValueKind::Int) return std::to_string(static_cast<i64>(v.payload));
    return {};
}

bool value_as_bool(const Model& m, u32 vid, bool fallback = false) {
    auto s = strip_leading_dot(value_as_string(m, vid));
    if (s == "true") return true;
    if (s == "false") return false;
    return fallback;
}

std::vector<std::string> value_as_string_list(const Model& m, u32 vid) {
    std::vector<std::string> out;
    if (vid == kNullId) return out;
    const auto& v = m.values[vid];
    if (v.kind != ValueKind::Container) return out;
    const auto& c = m.containers[static_cast<u32>(v.payload)];
    for (u32 i = 0; i < c.entries_cnt; ++i) {
        const auto& e = m.entries[m.chld[c.entries_off + i]];
        if (e.head != kNullId) {
            out.push_back(m.format_ref(e.head));
        } else if (e.tail != kNullId && m.tails[e.tail].kind == TailKind::Bare) {
            out.push_back(value_as_string(m, m.tails[e.tail].a));
        }
    }
    return out;
}

TypeKind parse_type_kind(std::string_view s) {
    if (!s.empty() && s[0] == '.') s.remove_prefix(1);
    if (s == "scalar") return TypeKind::Scalar;
    if (s == "record") return TypeKind::Record;
    if (s == "enum") return TypeKind::Enum;
    if (s == "node") return TypeKind::Node;
    if (s == "decorator") return TypeKind::Decorator;
    if (s == "alias") return TypeKind::Alias;
    return TypeKind::Record;
}

FieldDir parse_field_dir(std::string_view s) {
    if (!s.empty() && s[0] == '.') s.remove_prefix(1);
    if (s == "in") return FieldDir::In;
    if (s == "out") return FieldDir::Out;
    if (s == "inout") return FieldDir::InOut;
    return FieldDir::None;
}

MergePolicy parse_merge_policy(std::string_view s) {
    if (!s.empty() && s[0] == '.') s.remove_prefix(1);
    if (s == "shallow") return MergePolicy::Shallow;
    if (s == "deep") return MergePolicy::Deep;
    if (s == "replace") return MergePolicy::Replace;
    return MergePolicy::Conflict;
}

TargetKind parse_target_kind(std::string_view s) {
    if (!s.empty() && s[0] == '.') s.remove_prefix(1);
    if (s == "member") return TargetKind::Member;
    if (s == "type") return TargetKind::Type;
    if (s == "frame") return TargetKind::Frame;
    if (s == "param") return TargetKind::Param;
    return TargetKind::Entry;
}

RuleStage parse_rule_stage(std::string_view s) {
    if (!s.empty() && s[0] == '.') s.remove_prefix(1);
    if (s == "R1") return RuleStage::R1;
    if (s == "R2") return RuleStage::R2;
    if (s == "R3") return RuleStage::R3;
    if (s == "R4") return RuleStage::R4;
    return RuleStage::Check;
}

Connective parse_connective(std::string_view s) {
    if (!s.empty() && s[0] == '.') s.remove_prefix(1);
    if (s == "typed") return Connective::Typed;
    if (s == "bind") return Connective::Bind;
    if (s == "in") return Connective::In;
    if (s == "out") return Connective::Out;
    if (s == "inout") return Connective::InOut;
    if (s == "body") return Connective::Body;
    return Connective::Bare;
}

bool has_extend_decorator(const Model& m, const EntryRec& e) {
    for (u32 mid : m.expanded_mounts(e.mounts_off, e.mounts_cnt)) {
        const auto& mr = m.mounts[mid];
        if (!mr.is_ref && mr.path != kNullId) {
            std::string n = m.format_ref(mr.path);
            if (n == "Extend" || n == "/vsl/meta/Extend") return true;
        }
    }
    return false;
}

std::string type_ref_to_string(const Model& m, u32 tid) {
    if (tid == kNullId) return {};
    const auto& t = m.types[tid];
    if (t.kind == ::vsl::TypeKind::Named) return m.format_ref(t.a);
    if (t.kind == ::vsl::TypeKind::Seq) return "[" + type_ref_to_string(m, t.a) + "]";
    return {};
}

FieldDef parse_field_object(const Model& m, u32 cid) {
    FieldDef fd;
    const auto& c = m.containers[cid];
    for (u32 i = 0; i < c.entries_cnt; ++i) {
        const auto& e = m.entries[m.chld[c.entries_off + i]];
        if (e.head == kNullId || e.tail == kNullId) continue;
        std::string key = m.format_ref(e.head);
        const auto& tr = m.tails[e.tail];
        if (tr.kind != TailKind::Bind) continue;
        u32 vid = tr.a;
        if (key == "name") fd.name = value_as_string(m, vid);
        else if (key == "type") {
            const auto& v = m.values[vid];
            if (v.kind == ValueKind::Container) {
                auto elems = value_as_string_list(m, vid);
                fd.type = elems.empty() ? "[]" : ("[" + elems[0] + "]");
            } else {
                fd.type = value_as_string(m, vid);
            }
        } else if (key == "dir") fd.dir = parse_field_dir(value_as_string(m, vid));
        else if (key == "required") fd.required = value_as_bool(m, vid, false);
        else if (key == "default") fd.default_repr = value_as_string(m, vid);
        else if (key == "traits") fd.traits = value_as_string_list(m, vid);
    }
    return fd;
}

std::vector<FieldDef> parse_fields_list(const Model& m, u32 vid) {
    std::vector<FieldDef> out;
    if (vid == kNullId) return out;
    const auto& v = m.values[vid];
    if (v.kind != ValueKind::Container) return out;
    const auto& c = m.containers[static_cast<u32>(v.payload)];
    for (u32 i = 0; i < c.entries_cnt; ++i) {
        const auto& e = m.entries[m.chld[c.entries_off + i]];
        if (e.tail != kNullId && m.tails[e.tail].kind == TailKind::Bare) {
            u32 iv = m.tails[e.tail].a;
            if (iv != kNullId && m.values[iv].kind == ValueKind::Container) {
                out.push_back(parse_field_object(m, static_cast<u32>(m.values[iv].payload)));
            }
        }
    }
    return out;
}

std::vector<EmitAction> parse_emits_list(const Model& m, u32 vid) {
    std::vector<EmitAction> out;
    if (vid == kNullId) return out;
    const auto& v = m.values[vid];
    if (v.kind != ValueKind::Container) return out;
    const auto& c = m.containers[static_cast<u32>(v.payload)];
    for (u32 i = 0; i < c.entries_cnt; ++i) {
        const auto& e = m.entries[m.chld[c.entries_off + i]];
        if (e.tail != kNullId && m.tails[e.tail].kind == TailKind::Bare) {
            u32 iv = m.tails[e.tail].a;
            if (iv != kNullId && m.values[iv].kind == ValueKind::Container) {
                const auto& oc = m.containers[static_cast<u32>(m.values[iv].payload)];
                EmitAction act;
                for (u32 j = 0; j < oc.entries_cnt; ++j) {
                    const auto& oe = m.entries[m.chld[oc.entries_off + j]];
                    if (oe.head == kNullId || oe.tail == kNullId) continue;
                    const auto& otr = m.tails[oe.tail];
                    if (otr.kind != TailKind::Bind) continue;
                    std::string k = m.format_ref(oe.head);
                    std::string val = value_as_string(m, otr.a);
                    if (k == "kind") act.kind = strip_leading_dot(val);
                    else if (k == "name") act.name = val;
                    else if (k == "type") act.type = val;
                    else if (k == "dir") act.dir = parse_field_dir(val);
                    else if (k == "source") act.source = val;
                    else if (k == "from") act.from = val;
                    else if (k == "to") act.to = val;
                    else if (k == "edge_kind") act.edge_kind = strip_leading_dot(val);
                    else if (k == "each") act.each = strip_leading_dot(val);
                    else if (k == "filter") act.filter = val;
                    else if (k == "message") act.message = val;
                }
                if (!act.kind.empty()) out.push_back(std::move(act));
            }
        }
    }
    return out;
}

std::string qualify(const std::string& pkg, const std::string& name) {
    if (pkg.empty()) return name;
    if (pkg.back() == '/') return pkg + name;
    return pkg + "/" + name;
}

u32 get_block_container(const Model& m, const EntryRec& e) {
    if (e.tail == kNullId) return kNullId;
    const auto& tr = m.tails[e.tail];
    if (tr.kind != TailKind::Typed || tr.b == kNullId) return kNullId;
    const auto& init = m.tails[tr.b];
    if (init.kind == TailKind::Bare && init.a != kNullId &&
        m.values[init.a].kind == ValueKind::Container) {
        return static_cast<u32>(m.values[init.a].payload);
    }
    return kNullId;
}

}  // namespace

bool ProfileIndex::load_model(const Model& m, std::vector<ProfileDiag>& diags,
                              const LoadOptions& opts) {
    size_t err_before = diags.size();
    std::string pkg = m.package_ref != kNullId ? m.format_ref(m.package_ref) : std::string();

    for (u32 eid : m.root_entries) {
        const auto& e = m.entries[eid];
        if (e.head == kNullId || e.tail == kNullId) continue;
        const auto& tr = m.tails[e.tail];
        if (tr.kind != TailKind::Typed) continue;

        std::string name = m.format_ref(e.head);
        std::string qname = qualify(pkg, name);
        std::string meta_type = type_ref_to_string(m, tr.a);
        u32 blk = get_block_container(m, e);

        auto iter_bindings = [&](auto&& fn) {
            if (blk == kNullId) return;
            const auto& c = m.containers[blk];
            for (u32 i = 0; i < c.entries_cnt; ++i) {
                const auto& me = m.entries[m.chld[c.entries_off + i]];
                if (me.head == kNullId || me.tail == kNullId) continue;
                const auto& mtr = m.tails[me.tail];
                if (mtr.kind != TailKind::Bind) continue;
                fn(m.format_ref(me.head), mtr.a);
            }
        };

        if (meta_type == "Type" || meta_type == "/vsl/meta/Type") {
            TypeDef td;
            td.name = name;
            td.qname = qname;
            iter_bindings([&](const std::string& k, u32 vid) {
                if (k == "kind") td.kind = parse_type_kind(value_as_string(m, vid));
                else if (k == "base") td.bases = value_as_string_list(m, vid);
                else if (k == "domain") td.domain = value_as_string(m, vid);
                else if (k == "fields") td.fields = parse_fields_list(m, vid);
                else if (k == "values") td.enum_values = value_as_string_list(m, vid);
                else if (k == "traits") td.traits = value_as_string_list(m, vid);
                else if (k == "open") td.open = value_as_bool(m, vid, false);
                else if (k == "merge") td.merge = parse_merge_policy(value_as_string(m, vid));
                else if (k == "target") {
                    for (const auto& t : value_as_string_list(m, vid)) {
                        td.targets.push_back(parse_target_kind(t));
                    }
                }
            });

            if (has_extend_decorator(m, e)) {
                auto* existing = const_cast<TypeDef*>(find_type(name));
                if (!existing) existing = const_cast<TypeDef*>(find_type(qname));
                if (!existing) {
                    diags.push_back({"E0305", "cannot #[Extend] undefined Type `" + name + "`"});
                    continue;
                }
                if (!existing->open) {
                    diags.push_back({"E0309", "cannot #[Extend] closed Type `" + existing->qname + "` (set open = true)"});
                    continue;
                }
                for (const auto& nf : td.fields) {
                    auto dup = std::find_if(existing->fields.begin(), existing->fields.end(),
                                            [&](const FieldDef& f) { return f.name == nf.name; });
                    if (dup != existing->fields.end()) {
                        diags.push_back({"E0306", "#[Extend] field conflict `" + nf.name + "` on Type `" + existing->qname + "`"});
                    } else {
                        existing->fields.push_back(nf);
                    }
                }
                for (const auto& nt : td.traits) existing->traits.push_back(nt);
                continue;
            }

            bool is_bootstrap_pkg = (pkg == "/vsl/meta");
            if (types.find(qname) != types.end() && !(opts.allow_bootstrap_redefine && is_bootstrap_pkg)) {
                diags.push_back({"E0308", "duplicate Type definition `" + qname + "`"});
                continue;
            }
            type_aliases[td.name] = td.qname;
            types[td.qname] = std::move(td);
        } else if (meta_type == "Domain" || meta_type == "/vsl/meta/Domain") {
            DomainDef dd;
            dd.name = name;
            dd.qname = qname;
            iter_bindings([&](const std::string& k, u32 vid) {
                if (k == "allows") {
                    for (const auto& a : value_as_string_list(m, vid)) {
                        dd.allows.push_back(parse_connective(a));
                    }
                } else if (k == "ordered") {
                    dd.ordered = value_as_bool(m, vid, false);
                } else if (k == "default_type") {
                    dd.default_type = value_as_string(m, vid);
                }
            });
            bool is_bootstrap_pkg = (pkg == "/vsl/meta");
            if (domains.find(qname) != domains.end() && !(opts.allow_bootstrap_redefine && is_bootstrap_pkg)) {
                diags.push_back({"E0308", "duplicate Domain definition `" + qname + "`"});
                continue;
            }
            domain_aliases[dd.name] = dd.qname;
            domains[dd.qname] = std::move(dd);
        } else if (meta_type == "Trait" || meta_type == "/vsl/meta/Trait") {
            TraitDef td;
            td.name = name;
            td.qname = qname;
            iter_bindings([&](const std::string& k, u32 vid) {
                if (k == "implies") td.implies = value_as_string_list(m, vid);
                else if (k == "conflicts") td.conflicts = value_as_string_list(m, vid);
                else if (k == "applies_to") {
                    for (const auto& a : value_as_string_list(m, vid)) {
                        td.applies_to.push_back(parse_type_kind(a));
                    }
                }
            });
            if (traits.find(qname) != traits.end()) {
                diags.push_back({"E0308", "duplicate Trait definition `" + qname + "`"});
                continue;
            }
            trait_aliases[td.name] = td.qname;
            traits[td.qname] = std::move(td);
        } else if (meta_type == "Overlay" || meta_type == "/vsl/meta/Overlay") {
            OverlayDef od;
            od.name = name;
            od.qname = qname;
            iter_bindings([&](const std::string& k, u32 vid) {
                if (k == "base_field") od.base_field = value_as_string(m, vid);
                else if (k == "merge") od.merge = parse_merge_policy(value_as_string(m, vid));
                else if (k == "preserve_delta") od.preserve_delta = value_as_bool(m, vid, true);
            });
            if (overlays.find(qname) != overlays.end()) {
                diags.push_back({"E0308", "duplicate Overlay definition `" + qname + "`"});
                continue;
            }
            overlay_aliases[od.name] = od.qname;
            overlays[od.qname] = std::move(od);
        } else if (meta_type == "Rule" || meta_type == "/vsl/meta/Rule") {
            RuleDef rd;
            rd.name = name;
            rd.qname = qname;
            rd.id = qname;
            iter_bindings([&](const std::string& k, u32 vid) {
                if (k == "id") rd.id = value_as_string(m, vid);
                else if (k == "stage") rd.stage = parse_rule_stage(value_as_string(m, vid));
                else if (k == "match") rd.match = value_as_string(m, vid);
                else if (k == "guard") rd.guard = value_as_string(m, vid);
                else if (k == "emit") rd.emits = parse_emits_list(m, vid);
                else if (k == "diagnostic") rd.diagnostic = value_as_string(m, vid);
            });
            if (rules.find(qname) != rules.end()) {
                diags.push_back({"E0308", "duplicate Rule definition `" + qname + "`"});
                continue;
            }
            rule_aliases[rd.name] = rd.qname;
            rules[rd.qname] = std::move(rd);
        } else if (meta_type == "Binding" || meta_type == "/vsl/meta/Binding") {
            BindingDef bd;
            bd.name = name;
            bd.qname = qname;
            iter_bindings([&](const std::string& k, u32 vid) {
                if (k == "op") bd.op = value_as_string(m, vid);
                else if (k == "target") bd.target = value_as_string(m, vid);
                else if (k == "lower_to") bd.lower_to = value_as_string(m, vid);
                else if (k == "params_map" && vid != kNullId && m.values[vid].kind == ValueKind::Container) {
                    const auto& pm = m.containers[static_cast<u32>(m.values[vid].payload)];
                    for (u32 i = 0; i < pm.entries_cnt; ++i) {
                        const auto& pe = m.entries[m.chld[pm.entries_off + i]];
                        if (pe.head != kNullId && pe.tail != kNullId && m.tails[pe.tail].kind == TailKind::Bind) {
                            bd.params_map[m.format_ref(pe.head)] = value_as_string(m, m.tails[pe.tail].a);
                        }
                    }
                }
            });
            if (bindings.find(qname) != bindings.end()) {
                diags.push_back({"E0308", "duplicate Binding definition `" + qname + "`"});
                continue;
            }
            binding_aliases[bd.name] = bd.qname;
            bindings[bd.qname] = std::move(bd);
        }
    }
    ++generation_;
    // The memo depends only on the type table, which this call may have changed.
    {
        std::lock_guard<std::mutex> lk(resolve_cache_->mu);
        resolve_cache_->map.clear();
    }
    return diags.size() == err_before;
}

bool ProfileIndex::validate(std::vector<ProfileDiag>& diags) const {
    size_t err_before = diags.size();
    // 0 = unvisited, 1 = visiting, 2 = done
    std::unordered_map<std::string, int> state;

    auto dfs = [&](auto&& self, const std::string& qn) -> void {
        state[qn] = 1;
        const auto& td = types.at(qn);
        for (const auto& b : td.bases) {
            const auto* btd = find_type(b);
            if (!btd) continue;
            int st = state[btd->qname];
            if (st == 1) {
                diags.push_back({"E0307", "Type inheritance cycle involving `" + qn + "` -> `" + btd->qname + "`"});
            } else if (st == 0) {
                self(self, btd->qname);
            }
        }
        state[qn] = 2;
    };

    for (const auto& [qn, _] : types) {
        if (state[qn] == 0) dfs(dfs, qn);
    }
    return diags.size() == err_before;
}

}  // namespace vsl::profile
