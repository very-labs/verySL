#include "vsl/ext/ue_asset/ue_extension.hpp"
#include "vsl/ext/ue_asset/event_graph.hpp"
#include "vsl/ext/ue_asset/table_codec.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"

#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {

bool is_internal_bookkeeping_key(std::string_view key) noexcept {
    if (key.size() < 2 || key[0] != '_' || key[1] != '_') return false;
    if (key == "__fieldTags" || key == "__tags" || key == "__cleanTerm" ||
        key == "__noneName" || key == "__depthLimit" || key == "__note" ||
        key == "__valHex" || key == "__raw") {
        return true;
    }
    return key.size() >= 11 && key.substr(0, 11) == "__TRUNCATED";
}

ExportHygieneReport check_export_hygiene(const vsl::Model& m, bool check_idempotency) {
    ExportHygieneReport report;
    for (u32 eid = 1; eid < m.entries.size(); ++eid) {
        const u32 head = m.entries[eid].head;
        if (head == kNullId || head >= m.refs.size()) continue;
        const auto& ref = m.refs[head];
        for (u32 j = 0; j < ref.parts_cnt; ++j) {
            if (static_cast<size_t>(ref.parts_off) + j >= m.chld.size()) break;
            const u32 pid = m.chld[ref.parts_off + j];
            if (pid == kNullId || pid >= m.parts.size()) continue;
            const std::string_view name = m.str(m.parts[pid].name);
            if (is_internal_bookkeeping_key(name)) {
                ++report.leaked_key_count;
                if (report.leaked_keys.size() < 16) {
                    report.leaked_keys.emplace_back(name);
                }
            }
        }
    }

    if (check_idempotency) {
        const std::string p1 = vsl::text::print_model(m);
        const auto parsed = vsl::text::parse_text(p1);
        if (parsed.diags.has_errors()) {
            report.print_idempotent = false;
        } else {
            const std::string p2 = vsl::text::print_model(parsed.model);
            report.print_idempotent = (p1 == p2);
        }
    }
    return report;
}

namespace {

std::string read_all_text(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs) return {};
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

class UeK2BackendEmitter final : public host::IBackendEmitter {
public:
    std::string target_name() const override { return "ue_k2"; }

    host::BackendOutput emit(const rules::RuleContext& ctx,
                             const profile::ProfileIndex& profile) const override {
        auto out = host::emit_with_bindings(
            ctx, profile, "ue_k2",
            [](const sema::GraphNode& node,
               const rules::RuleContext& rctx,
               host::BackendOutput& bo) -> bool {
                if (node.type_name == "K2NativeCustomOp") {
                    host::EmittedOp op;
                    op.target_op = "K2Node_NativeFallback";
                    op.node_path = node.canonical_path;
                    op.source_type = node.type_name;
                    op.via_vsl_binding = false;
                    op.params.emplace_back("node", node.name);
                    if (auto it = rctx.node_provenance.find(node.id);
                        it != rctx.node_provenance.end()) {
                        op.provenance = it->second;
                    }
                    bo.ops.push_back(std::move(op));
                    return true;
                }
                return false;
            });

        std::ostringstream oss;
        for (const auto& op : out.ops) {
            oss << op.target_op << " " << op.node_path
                << (op.via_vsl_binding ? " [vsl-binding]" : " [native-fallback]") << "\n";
        }
        out.artifact_text = oss.str();
        return out;
    }
};

}  // namespace

UeAssetExtension::UeAssetExtension(std::string profiles_root_dir, std::string version)
    : profiles_root_(std::move(profiles_root_dir)), version_(std::move(version)) {}

host::ExtensionMeta UeAssetExtension::meta() const {
    return {"ext.ue_asset", version_, {}};
}

static void bind_codec_bases(CodecRegistry& codecs, const BootstrapRegistry& index, const GraphNodeRegistry& rules) {
    const auto reflection = std::make_shared<const BootstrapRegistry>(index);
    register_graph_pin_codec(codecs, reflection);
    register_table_codecs(codecs);
    codecs.set_super_resolver([reflection, rules](std::string_view path) {
        auto base = reflection->super_of(path);
        if (base.empty()) {
            if (const auto* rule = rules.find(path)) return rule->tail_base;
        }
        return base;
    });
}

bool UeAssetExtension::load_snapshot(const Model& model, std::string& error) {
    BootstrapRegistry index;
    NativeLayoutRegistry layouts;
    if (!index.load_snapshot(model, error) || !layouts.load_snapshot(model, error)) return false;
    bind_codec_bases(codecs_, index, rules_);
    reflection_ = std::move(index);
    layouts_ = std::move(layouts);
    return true;
}

bool UeAssetExtension::load_files(const BootstrapLayers& layers, std::string& error) {
    BootstrapRegistry index;
    NativeLayoutRegistry layouts;
    if (!layouts.load_files(layers, index, error)) return false;
    bind_codec_bases(codecs_, index, rules_);
    reflection_ = std::move(index);
    layouts_ = std::move(layouts);
    return true;
}

bool UeAssetExtension::load_reflection(const BootstrapLayers& layers, std::string& error) {
    return load_files(layers, error);
}

bool UeAssetExtension::register_into(host::ExtensionHost& host, std::string& error_out) {
    namespace fs = std::filesystem;
    const auto root = fs::path(profiles_root_) / "built-in";

    // The host indexes short names. Keep bootstrap types out of its business profile.
    host::ExtensionHost isolated;
    auto load = [&](host::ExtensionHost& target, const fs::path& path) {
        std::string txt = read_all_text(path);
        if (txt.empty()) {
            error_out = "missing UE profile file: " + path.string();
            return false;
        }
        std::vector<profile::ProfileDiag> pdiags;
        if (!target.load_profile_text(txt, pdiags)) {
            error_out = "failed to load UE profile: " + path.string();
            return false;
        }
        return true;
    };
    if (!load(isolated, root / "bootstrap" / "ue_base.vsl") ||
        !load(isolated, root / "bootstrap" / "ue_reflection.vsl") ||
        !load(isolated, root / "bootstrap" / "ue_codec.vsl")) return false;

    auto dirs = codec_directories;
    dirs.additions.insert(dirs.additions.begin(), (root / "serialization" / "codecs").string());
    auto staged = codecs_;

    auto rules = rules_;
    if (!rules.load_directory(root / "nodes" / "blueprint", error_out)) return false;
    bind_codec_bases(staged, reflection_, rules);
    if (!staged.load_directories(dirs, error_out)) return false;
    if (!host.profile().find_type("UEEventListenNode") && !load(host, root / "nodes" / "ue_graph.vsl")) return false;
    rules_ = std::move(rules);
    bootstrap_ = std::move(isolated.profile());
    codecs_ = std::move(staged);
    host.register_backend(std::make_shared<UeK2BackendEmitter>());
    return true;
}

void UeAssetExtension::unregister_from(host::ExtensionHost& host) {
    host.unregister_backend("ue_k2");
}

}  // namespace vsl::ext::ue_asset
