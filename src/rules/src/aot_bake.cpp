#include "vsl/rules/aot_bake.hpp"

#include <exception>

namespace vsl::rules {

AotBakeResult bake_aot_expansion(const Model& source,
                                 const profile::ProfileIndex& profile,
                                 const AotBakeOptions& opts) {
    AotBakeResult out;

    out.sema = sema::analyze(source, profile);
    if (opts.fail_on_sema_error && out.sema.has_errors()) {
        for (const auto& d : out.sema.diags) {
            if (!d.code.empty() && d.code[0] == 'E') {
                out.error = "sema error [" + d.code + "]: " + d.message;
                break;
            }
        }
        if (out.error.empty()) out.error = "sema analysis reported errors";
        return out;
    }

    RuleRegistry default_reg;
    const RuleRegistry& reg = opts.rules ? *opts.rules : default_reg;

    RuleContext ctx =
        opts.compiled
            ? reg.run_with_compiled(source, profile, out.sema, *opts.compiled,
                                    opts.max_stage, opts.max_expand_rounds)
            : reg.run(source, profile, out.sema, opts.max_stage, opts.max_expand_rounds);

    out.rule_diags = ctx.diags;
    if (opts.fail_on_rule_error && ctx.has_errors()) {
        for (const auto& d : ctx.diags) {
            if (!d.code.empty() && d.code[0] == 'E') {
                out.error = "rule error [" + d.code + "]: " + d.message;
                break;
            }
        }
        if (out.error.empty()) out.error = "rule pipeline reported errors";
        return out;
    }

    for (u32 nid = 1; nid < ctx.graph.nodes.size(); ++nid) {
        if (ctx.is_replaced(nid)) {
            ++out.replaced_node_count;
        } else {
            ++out.active_node_count;
        }
    }
    for (const auto& e : ctx.graph.edges) {
        if (e.from_node == 0 || e.from_node >= ctx.graph.nodes.size()) continue;
        if (e.to_node == 0 || e.to_node >= ctx.graph.nodes.size()) continue;
        if (ctx.is_replaced(e.from_node) || ctx.is_replaced(e.to_node)) continue;
        ++out.active_edge_count;
    }

    out.lowered_model = export_lowered_model(ctx, !opts.strip_provenance);

    if (opts.emit_vslb) {
        try {
            wire::EncodeOptions eopts;
            eopts.include_hashes = opts.include_hashes;
            eopts.include_spans = false;
            eopts.include_source = false;
            eopts.include_index = opts.include_index;
            eopts.lowered_root_paths = true;
            eopts.index_kind = opts.index_kind;
            eopts.aligned_arrays = opts.aligned_arrays;
            out.vslb_bytes = wire::encode(out.lowered_model, eopts);
        } catch (const std::exception& ex) {
            out.error = std::string("VSLB encode failed: ") + ex.what();
            return out;
        }
    }

    if (opts.emit_command_stream) {
        try {
            CommandStreamWriter writer;
            if (opts.strip_provenance) {
                ctx.node_provenance.clear();
                ctx.diags.clear(); // Diagnostics remain available in the build result.
            }
            std::vector<RuleDiag> compile_diags;
            emit_lowered_command_stream(ctx, writer, opts.compile_ops, opts.target,
                                        opts.max_stage, &compile_diags);
            for (auto& d : compile_diags) {
                out.rule_diags.push_back(std::move(d));
            }
            if (opts.fail_on_rule_error) {
                for (const auto& d : out.rule_diags) {
                    if (!d.code.empty() && d.code[0] == 'E') {
                        out.error = "compile op error [" + d.code + "]: " + d.message;
                        return out;
                    }
                }
            }
            out.command_count = writer.op_count();
            out.command_stream_bytes = writer.finish();
        } catch (const std::exception& ex) {
            out.error = std::string("command stream emit failed: ") + ex.what();
            return out;
        }
    }

    out.ok = true;
    return out;
}

}  // namespace vsl::rules
