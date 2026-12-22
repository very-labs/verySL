#include "vsl/host/host.hpp"

#include "vsl/text/parser.hpp"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <fstream>
#include <sstream>

namespace vsl::host {

namespace {

/// Read a direct child field's string representation from a node's body container
/// when the node did not go through Overlay field materialization.
std::string read_direct_field(const Model& m, u32 entry_id, std::string_view field_name) {
    if (entry_id == kNullId || entry_id >= m.entries.size()) return {};
    const auto& e = m.entries[entry_id];
    if (e.tail == kNullId || e.tail >= m.tails.size()) return {};
    auto body_of = [&](u32 tid) -> u32 {
        if (tid == kNullId || tid >= m.tails.size()) return kNullId;
        const auto& t = m.tails[tid];
        if (t.kind == TailKind::Body) return t.a;
        if (t.kind == TailKind::Out) return t.c;
        u32 vid = kNullId;
        if (t.kind == TailKind::Bind || t.kind == TailKind::In || t.kind == TailKind::Bare) {
            vid = t.a;
        } else if (t.kind == TailKind::Typed && t.b != kNullId && t.b < m.tails.size()) {
            const auto& init = m.tails[t.b];
            if (init.kind == TailKind::Body) return init.a;
            if (init.kind == TailKind::Bind || init.kind == TailKind::In ||
                init.kind == TailKind::Bare) {
                vid = init.a;
            }
        }
        if (vid != kNullId && vid < m.values.size() &&
            m.values[vid].kind == ValueKind::Container) {
            return static_cast<u32>(m.values[vid].payload);
        }
        return kNullId;
    };
    const u32 cid = body_of(e.tail);
    if (cid == kNullId || cid >= m.containers.size()) return {};
    const auto& c = m.containers[cid];
    if (c.entries_off > m.chld.size() || c.entries_cnt > m.chld.size() - c.entries_off) return {};
    for (u32 i = 0; i < c.entries_cnt; ++i) {
        const u32 ceid = m.chld[c.entries_off + i];
        if (ceid == kNullId || ceid >= m.entries.size()) continue;
        const auto& ce = m.entries[ceid];
        if (ce.head == kNullId || m.format_ref(ce.head) != field_name) continue;
        if (ce.tail == kNullId || ce.tail >= m.tails.size()) return {};
        const auto& ct = m.tails[ce.tail];
        u32 vid = kNullId;
        if (ct.kind == TailKind::Bind || ct.kind == TailKind::In || ct.kind == TailKind::Bare) {
            vid = ct.a;
        } else if (ct.kind == TailKind::Typed && ct.b != kNullId && ct.b < m.tails.size()) {
            const auto& init = m.tails[ct.b];
            if (init.kind == TailKind::Bind || init.kind == TailKind::In ||
                init.kind == TailKind::Bare) {
                vid = init.a;
            }
        }
        if (vid == kNullId || vid >= m.values.size()) return {};
        const auto& v = m.values[vid];
        switch (v.kind) {
            case ValueKind::String: return std::string(m.str(static_cast<u32>(v.payload)));
            case ValueKind::Int: return std::to_string(static_cast<i64>(v.payload));
            case ValueKind::Float: {
                char buf[64];
                std::snprintf(buf, sizeof(buf), "%.17g", std::bit_cast<double>(v.payload));
                return std::string(buf);
            }
            case ValueKind::Ref: return m.format_ref(static_cast<u32>(v.payload));
            case ValueKind::Eval: return "${" + m.format_ref(static_cast<u32>(v.payload)) + "}";
            default: return {};
        }
    }
    return {};
}

/// Emit one node via declarative `.vsl` Binding, else the procedural fallback.
/// Returns false when neither claimed it.
bool emit_node(const rules::RuleContext& ctx, const profile::ProfileIndex& profile,
               std::string_view target, const sema::GraphNode& node,
               const FallbackEmitFn& fallback_fn, BackendOutput& out) {
    const auto* binding = profile.find_binding(target, node.type_name);
    if (binding) {
        EmittedOp op;
        op.target_op = binding->lower_to;
        op.node_path = node.canonical_path;
        op.source_type = node.type_name;
        op.via_vsl_binding = true;
        if (auto pit = ctx.node_provenance.find(node.id); pit != ctx.node_provenance.end()) {
            op.provenance = pit->second;
        }
        auto mit = ctx.sema.materialized_fields.find(node.canonical_path);
        std::vector<std::pair<std::string, std::string>> sorted_params(
            binding->params_map.begin(), binding->params_map.end());
        std::sort(sorted_params.begin(), sorted_params.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        for (const auto& [dst_param, src_field] : sorted_params) {
            std::string val;
            if (mit != ctx.sema.materialized_fields.end()) {
                if (auto fit = mit->second.find(src_field); fit != mit->second.end()) {
                    val = fit->second;
                }
            }
            if (val.empty() && !src_field.empty() && src_field[0] != '.') {
                val = read_direct_field(ctx.model, node.entry_id, src_field);
            }
            if (val.empty() && src_field == ".name") val = node.name;
            else if (val.empty() && src_field == ".path") val = node.canonical_path;
            else if (val.empty() && src_field == ".type") val = node.type_name;
            op.params.emplace_back(dst_param, val);
        }
        out.ops.push_back(std::move(op));
        return true;
    }
    if (fallback_fn) return fallback_fn(node, ctx, out);
    return false;
}

}  // namespace

BackendOutput emit_with_bindings(const rules::RuleContext& ctx,
                                 const profile::ProfileIndex& profile,
                                 std::string_view target,
                                 const FallbackEmitFn& fallback_fn) {
    BackendOutput out;
    out.target = std::string(target);

    for (const auto& node : ctx.graph.nodes) {
        if (ctx.is_replaced(node.id)) continue;
        if (node.type_name.empty()) continue;
        (void)emit_node(ctx, profile, target, node, fallback_fn, out);
    }
    return out;
}

BackendOutput emit_with_ops(const rules::RuleContext& ctx,
                            const profile::ProfileIndex& profile,
                            const rules::CompileOpRegistry& ops,
                            std::string_view target,
                            const FallbackEmitFn& fallback_fn) {
    BackendOutput out;
    out.target = std::string(target);

    for (const auto& node : ctx.graph.nodes) {
        if (ctx.is_replaced(node.id)) continue;
        if (node.type_name.empty()) continue;

        // Runtime-registered operators win over declarative Bindings, so a Host
        // can override a `.vsl` mapping without editing the Profile.
        rules::CompileOpInput in;
        in.model = &ctx.model;
        in.profile = &profile;
        in.sema = &ctx.sema;
        in.ctx = &ctx;
        in.node = &node;
        in.target = std::string(target);

        rules::CompileOpResult r = ops.lower(in);
        if (r.handled) {
            EmittedOp op;
            op.target_op = std::move(r.target_op);
            op.node_path = node.canonical_path;
            op.source_type = node.type_name;
            op.via_vsl_binding = false;
            op.params = std::move(r.params);
            if (auto pit = ctx.node_provenance.find(node.id); pit != ctx.node_provenance.end()) {
                op.provenance = pit->second;
            }
            out.ops.push_back(std::move(op));
            for (auto& d : r.diags) {
                out.diags.push_back({d.code, d.origin_path, d.message});
            }
            continue;
        }

        (void)emit_node(ctx, profile, target, node, fallback_fn, out);
    }
    return out;
}

ExtensionHost::ExtensionHost()
    : profile_(profile::ProfileIndex::with_bootstrap()) {}

bool ExtensionHost::load_profile_text(std::string_view src,
                                      std::vector<profile::ProfileDiag>& diags) {
    auto parsed = text::parse_text(src);
    if (parsed.diags.has_errors()) {
        for (const auto& d : parsed.diags.items) {
            diags.push_back({d.code, d.message});
        }
        return false;
    }
    profile::ProfileIndex staged = profile_;
    profile::LoadOptions opts;
    opts.allow_bootstrap_redefine = true;
    bool ok = staged.load_model(parsed.model, diags, opts);
    bool valid = staged.validate(diags);
    if (!ok || !valid) return false;
    profile_ = std::move(staged);
    ++generation_;
    return true;
}

bool ExtensionHost::is_loaded(std::string_view name) const {
    for (const auto& e : extensions_) {
        if (e->meta().name == name) return true;
    }
    return false;
}

std::vector<ExtensionMeta> ExtensionHost::loaded_extensions() const {
    std::vector<ExtensionMeta> out;
    out.reserve(extensions_.size());
    for (const auto& e : extensions_) out.push_back(e->meta());
    return out;
}

bool ExtensionHost::load_profile_file(const std::filesystem::path& path,
                                      std::vector<profile::ProfileDiag>& diags) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        diags.push_back({"E0001", "cannot open profile file"});
        return false;
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    if (ifs.bad()) {
        diags.push_back({"E0001", "failed reading profile file"});
        return false;
    }
    return load_profile_text(oss.str(), diags);
}

bool ExtensionHost::load_extension(std::shared_ptr<IExtension> ext, std::string& error_out) {
    if (!ext) {
        error_out = "null extension";
        return false;
    }
    auto m = ext->meta();
    if (m.name.empty()) {
        error_out = "extension name cannot be empty";
        return false;
    }
    if (is_loaded(m.name)) {
        error_out = "extension '" + m.name + "' is already loaded";
        return false;
    }
    for (const auto& dep : m.dependencies) {
        if (!is_loaded(dep)) {
            error_out = "extension '" + m.name + "' requires missing dependency '" + dep + "'";
            return false;
        }
    }
    if (!ext->register_into(*this, error_out)) {
        if (error_out.empty()) error_out = "extension '" + m.name + "' registration failed";
        return false;
    }
    extensions_.push_back(std::move(ext));
    ++generation_;
    return true;
}

bool ExtensionHost::unload_extension(std::string_view name, std::string& error_out) {
    // Prevent unloading if another loaded extension depends on it
    for (const auto& e : extensions_) {
        auto m = e->meta();
        if (m.name == name) continue;
        for (const auto& dep : m.dependencies) {
            if (dep == name) {
                error_out = "cannot unload '" + std::string(name) + "': required by '" + m.name + "'";
                return false;
            }
        }
    }
    auto it = std::find_if(extensions_.begin(), extensions_.end(),
                           [&](const auto& e) { return e->meta().name == name; });
    if (it == extensions_.end()) {
        error_out = "extension '" + std::string(name) + "' is not loaded";
        return false;
    }
    (*it)->unregister_from(*this);
    extensions_.erase(it);
    ++generation_;
    return true;
}

bool ExtensionHost::replace_extension(std::shared_ptr<IExtension> ext, std::string& error_out) {
    if (!ext) {
        error_out = "null extension";
        return false;
    }
    auto m = ext->meta();
    auto it = std::find_if(extensions_.begin(), extensions_.end(),
                           [&](const auto& e) { return e->meta().name == m.name; });
    if (it == extensions_.end()) {
        return load_extension(std::move(ext), error_out);
    }
    for (const auto& dep : m.dependencies) {
        if (!is_loaded(dep)) {
            error_out = "extension '" + m.name + "' requires missing dependency '" + dep + "'";
            return false;
        }
    }
    auto old_ext = *it;
    old_ext->unregister_from(*this);
    if (!ext->register_into(*this, error_out)) {
        std::string rollback_err;
        (void)old_ext->register_into(*this, rollback_err);
        if (error_out.empty()) error_out = "replacement registration failed for '" + m.name + "'";
        return false;
    }
    *it = std::move(ext);
    ++generation_;
    return true;
}

void ExtensionHost::register_backend(std::shared_ptr<IBackendEmitter> emitter) {
    if (!emitter) return;
    backends_[emitter->target_name()] = std::move(emitter);
    ++generation_;
}

void ExtensionHost::register_backend(std::string target, BackendEmitFn emit_fn) {
    if (target.empty() || !emit_fn) return;
    class FnBackendEmitter final : public IBackendEmitter {
    public:
        FnBackendEmitter(std::string t, BackendEmitFn f) : target_(std::move(t)), fn_(std::move(f)) {}
        std::string target_name() const override { return target_; }
        BackendOutput emit(const rules::RuleContext& ctx,
                           const profile::ProfileIndex& profile) const override {
            return fn_(ctx, profile);
        }
    private:
        std::string target_;
        BackendEmitFn fn_;
    };
    register_backend(std::make_shared<FnBackendEmitter>(std::move(target), std::move(emit_fn)));
}

bool ExtensionHost::unregister_backend(std::string_view target) {
    auto it = backends_.find(std::string(target));
    if (it == backends_.end()) return false;
    backends_.erase(it);
    ++generation_;
    return true;
}

const IBackendEmitter* ExtensionHost::find_backend(std::string_view target) const {
    auto it = backends_.find(std::string(target));
    return it == backends_.end() ? nullptr : it->second.get();
}

CompileResult ExtensionHost::compile(const Model& model,
                                     std::string_view target_backend,
                                     const sema::EvalContext& eval_ctx,
                                     rules::Stage max_stage,
                                     u32 max_expand_rounds) const {
    CompileResult res;
    res.sema = sema::analyze(model, profile_, eval_ctx, &workspace_, &validators_);
    res.rules_ctx.emplace(rules_.run(model, profile_, res.sema, max_stage, max_expand_rounds));

    if (!target_backend.empty()) {
        const auto* emitter = find_backend(target_backend);
        if (!emitter) {
            BackendOutput bo;
            bo.target = std::string(target_backend);
            bo.diags.push_back({"E0501", "", "unknown backend target '" + std::string(target_backend) + "'"});
            res.backend = std::move(bo);
        } else {
            res.backend = emitter->emit(*res.rules_ctx, profile_);
        }
    }
    return res;
}

}  // namespace vsl::host
