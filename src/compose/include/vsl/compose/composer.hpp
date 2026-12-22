#pragma once

#include "vsl/model/arena.hpp"

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vsl::compose {

/// Pluggable layer source resolver (in-memory, filesystem, VFS, or pre-encoded VSLB).
class ILayerResolver {
public:
    virtual ~ILayerResolver() = default;
    virtual bool resolve_layer(std::string_view layer_path,
                               Model& out_model,
                               std::string& err) const = 0;
};

/// In-memory layer resolver supporting `.vsl` text, `.vslb` binary, or pre-built `Model` layers.
class MemoryLayerResolver final : public ILayerResolver {
public:
    void add_text_layer(std::string path, std::string vsl_text);
    void add_vslb_layer(std::string path, std::vector<u8> vslb_bytes);
    void add_model_layer(std::string path, Model model);

    bool resolve_layer(std::string_view layer_path,
                       Model& out_model,
                       std::string& err) const override;

private:
    std::unordered_map<std::string, std::string> text_layers_;
    std::unordered_map<std::string, std::vector<u8>> vslb_layers_;
    std::unordered_map<std::string, Model> model_layers_;
};

struct ComposeOptions {
    /// Sublayer paths ordered weakest -> strongest (later layers override earlier ones).
    std::vector<std::string> sublayers;
    /// Keep `#[Variant{ set = "lod", value = "high" }]` when the selection matches.
    std::unordered_map<std::string, std::string> variants;
    /// Prune entries decorated with `#[Inactive]` after composition.
    bool prune_inactive = true;
};

struct ComposeResult {
    bool ok = false;
    Model model;
    std::vector<std::string> applied_layers;
    std::vector<std::string> errors;
};

/// Merge weakest to strongest by name. The first package wins and imports append.
/// Consume `#[Reset]` for a subtree and a leading `#[ResetLayer] __VslLayer` for the document.
ComposeResult compose_layers(const ILayerResolver& resolver, const ComposeOptions& opts);

/// Convenience overload composing an ordered list of in-memory Models (weakest -> strongest).
ComposeResult compose_models(const std::vector<Model>& layers,
                             const std::unordered_map<std::string, std::string>& variants = {},
                             bool prune_inactive = true);

/// Generate overrides for composed documents. Use tombstones for deletions,
/// subtree resets for positional edits and whole-layer replacement when root
/// order or frames cannot be represented by keyed overrides.
Model compute_sparse_over(const Model& base, const Model& edited);

}  // namespace vsl::compose
