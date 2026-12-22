#pragma once

#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/graph_node_registry.hpp"
#include "vsl/ext/ue_asset/native_layout.hpp"
#include "vsl/host/host.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace vsl::ext::ue_asset {

/// Single source of truth for internal codec/walker bookkeeping keys that must never leak
/// into user-facing exported `.vsl` models.
bool is_internal_bookkeeping_key(std::string_view key) noexcept;

struct ExportHygieneReport {
    size_t leaked_key_count = 0;
    std::vector<std::string> leaked_keys;
    bool print_idempotent = true;

    bool ok() const noexcept { return leaked_key_count == 0 && print_idempotent; }
};

/// Executable hygiene gate: verifies zero internal bookkeeping key leaks across all entries
/// and optionally confirms canonical print idempotency (`print(parse(print(m))) == print(m)`).
ExportHygieneReport check_export_hygiene(const vsl::Model& m, bool check_idempotency = true);

/// Modular L5 Host Extension bundling UE core/codec/graph `.vsl` Profiles,
/// the schema-driven `CodecRegistry`, and the hybrid `ue_k2` backend emitter.
class UeAssetExtension final : public host::IExtension {
public:
    explicit UeAssetExtension(std::string profiles_root_dir, std::string version = "0.1.0");

    host::ExtensionMeta meta() const override;
    bool register_into(host::ExtensionHost& host, std::string& error_out) override;
    void unregister_from(host::ExtensionHost& host) override;

    CodecRegistry& codecs() { return codecs_; }
    const CodecRegistry& codecs() const { return codecs_; }
    const profile::ProfileIndex& bootstrap_profile() const { return bootstrap_; }
    const BootstrapRegistry& reflection() const { return reflection_; }
    const NativeLayoutRegistry& layouts() const { return layouts_; }
    GraphNodeRegistry& graph_rules() { return rules_; }
    const GraphNodeRegistry& graph_rules() const { return rules_; }
    bool load_snapshot(const Model&, std::string& error);
    bool load_files(const BootstrapLayers&, std::string& error);
    bool load_reflection(const BootstrapLayers&, std::string& error);
    /// Configure external roots before registering the extension.
    CodecDirectories codec_directories;

private:
    std::string profiles_root_;
    std::string version_;
    profile::ProfileIndex bootstrap_;
    CodecRegistry codecs_;
    BootstrapRegistry reflection_;
    NativeLayoutRegistry layouts_;
    GraphNodeRegistry rules_;
};

}  // namespace vsl::ext::ue_asset
