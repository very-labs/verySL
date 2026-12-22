#pragma once

#include "vsl/model/arena.hpp"
#include "vsl/profile/profile.hpp"
#include "vsl/rules/compile_ops.hpp"
#include "vsl/rules/pipeline.hpp"
#include "vsl/sema/sema.hpp"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace vsl::host {

struct ExtensionMeta {
    std::string name;
    std::string version;
    std::vector<std::string> dependencies;
};

struct BackendDiag {
    std::string code;
    std::string path;
    std::string message;
};

struct EmittedOp {
    std::string target_op;
    std::string node_path;
    std::string source_type;
    bool via_vsl_binding = false;  // true = mapped declaratively via .vsl Binding; false = C++/script fallback
    std::vector<std::pair<std::string, std::string>> params;
    std::optional<rules::Provenance> provenance;
};

struct BackendOutput {
    std::string target;
    std::vector<EmittedOp> ops;
    std::vector<BackendDiag> diags;
    std::string artifact_text;

    bool has_errors() const {
        for (const auto& d : diags) {
            if (!d.code.empty() && d.code[0] == 'E') return true;
        }
        return false;
    }
};

/// Fallback handler invoked when no declarative `.vsl` Binding matches a lowered GraphNode.
/// Designed so C++ or an external scripting engine can plug in procedural logic modularly.
using FallbackEmitFn = std::function<bool(const sema::GraphNode&,
                                          const rules::RuleContext&,
                                          BackendOutput&)>;

/// Helper for backends: emits all active (non-replaced) lowered nodes by first checking
/// declarative L2 `.vsl` `Binding` definitions for `(target, node.type_name)`, and falling back
/// to `fallback_fn` only when procedural logic is required.
BackendOutput emit_with_bindings(const rules::RuleContext& ctx,
                                 const profile::ProfileIndex& profile,
                                 std::string_view target,
                                 const FallbackEmitFn& fallback_fn = {});

/// Like `emit_with_bindings`, but consults runtime-registered `ICompileOp`s first.
/// A registered operator therefore overrides a declarative `.vsl` Binding for the
/// nodes it claims, without editing the Profile.
BackendOutput emit_with_ops(const rules::RuleContext& ctx,
                            const profile::ProfileIndex& profile,
                            const rules::CompileOpRegistry& ops,
                            std::string_view target,
                            const FallbackEmitFn& fallback_fn = {});

/// Pluggable backend emitter interface (L5 Host layer, strictly outside L0-L4).
class IBackendEmitter {
public:
    virtual ~IBackendEmitter() = default;
    virtual std::string target_name() const = 0;
    virtual BackendOutput emit(const rules::RuleContext& ctx,
                               const profile::ProfileIndex& profile) const = 0;
};

using BackendEmitFn = std::function<BackendOutput(const rules::RuleContext&,
                                                  const profile::ProfileIndex&)>;

class ExtensionHost;

/// Modular host extension unit (can contribute Profiles, ValidationRules, RulePasses, and Backends).
class IExtension {
public:
    virtual ~IExtension() = default;
    virtual ExtensionMeta meta() const = 0;
    virtual bool register_into(ExtensionHost& host, std::string& error_out) = 0;
    virtual void unregister_from(ExtensionHost& host) = 0;
};

struct CompileResult {
    sema::SemaResult sema;
    std::optional<rules::RuleContext> rules_ctx;
    std::optional<BackendOutput> backend;

    CompileResult() = default;
    CompileResult(const CompileResult&) = delete;
    CompileResult& operator=(const CompileResult&) = delete;

    // Rebind rules_ctx->sema to `this->sema` so moving a CompileResult never
    // leaves RuleContext::sema dangling on the moved-from object.
    CompileResult(CompileResult&& other) noexcept
        : sema(std::move(other.sema)), backend(std::move(other.backend)) {
        move_rules_ctx(other);
    }

    CompileResult& operator=(CompileResult&& other) noexcept {
        if (this == &other) return *this;
        rules_ctx.reset();
        sema = std::move(other.sema);
        backend = std::move(other.backend);
        move_rules_ctx(other);
        return *this;
    }

    bool has_errors() const {
        if (sema.has_errors()) return true;
        if (rules_ctx && rules_ctx->has_errors()) return true;
        if (backend && backend->has_errors()) return true;
        return false;
    }

private:
    void move_rules_ctx(CompileResult& other) noexcept {
        if (!other.rules_ctx) return;
        rules_ctx.emplace(rules::RuleContext{
            other.rules_ctx->model,
            other.rules_ctx->profile,
            this->sema,
            std::move(other.rules_ctx->graph),
            std::move(other.rules_ctx->preview_ports),
            std::move(other.rules_ctx->node_provenance),
            std::move(other.rules_ctx->edge_provenance),
            std::move(other.rules_ctx->replaced_nodes),
            std::move(other.rules_ctx->diags),
            std::move(other.rules_ctx->in_edges_),
            std::move(other.rules_ctx->out_edges_),
            other.rules_ctx->edge_index_built_,
        });
        other.rules_ctx.reset();
    }
};

/// L5 Host container composing Profile, Workspace, ValidationRegistry, RuleRegistry, and Backends.
/// Supports dependency-checked extension loading and hot-unloading.
class ExtensionHost {
public:
    ExtensionHost();

    profile::ProfileIndex& profile() { return profile_; }
    const profile::ProfileIndex& profile() const { return profile_; }

    sema::Workspace& workspace() { return workspace_; }
    const sema::Workspace& workspace() const { return workspace_; }

    sema::ValidationRegistry& validators() { return validators_; }
    const sema::ValidationRegistry& validators() const { return validators_; }

    rules::RuleRegistry& rules() { return rules_; }
    const rules::RuleRegistry& rules() const { return rules_; }

    rules::CompileOpRegistry& compile_ops() { return compile_ops_; }
    const rules::CompileOpRegistry& compile_ops() const { return compile_ops_; }

    bool load_profile_text(std::string_view src, std::vector<profile::ProfileDiag>& diags);
    bool load_profile_file(const std::filesystem::path& path, std::vector<profile::ProfileDiag>& diags);

    bool load_extension(std::shared_ptr<IExtension> ext, std::string& error_out);
    bool unload_extension(std::string_view name, std::string& error_out);
    /// Atomically replace an already-loaded extension module (unregisters old, registers new).
    bool replace_extension(std::shared_ptr<IExtension> ext, std::string& error_out);
    bool is_loaded(std::string_view name) const;
    std::vector<ExtensionMeta> loaded_extensions() const;

    void register_backend(std::shared_ptr<IBackendEmitter> emitter);
    void register_backend(std::string target, BackendEmitFn emit_fn);
    bool unregister_backend(std::string_view target);
    const IBackendEmitter* find_backend(std::string_view target) const;

    u64 generation() const { return generation_; }

    /// Run full L3 (sema) -> L4 (rules) -> optional L5 (backend emitter) pipeline.
    CompileResult compile(const Model& model,
                          std::string_view target_backend = "",
                          const sema::EvalContext& eval_ctx = {},
                          rules::Stage max_stage = rules::Stage::R4_Lower,
                          u32 max_expand_rounds = 16) const;

private:
    profile::ProfileIndex profile_;
    sema::Workspace workspace_;
    sema::ValidationRegistry validators_;
    rules::RuleRegistry rules_;
    rules::CompileOpRegistry compile_ops_;
    std::unordered_map<std::string, std::shared_ptr<IBackendEmitter>> backends_;
    std::vector<std::shared_ptr<IExtension>> extensions_;
    u64 generation_ = 1;
};

class ScopedExtension {
public:
    ScopedExtension() = default;
    ScopedExtension(ExtensionHost& host, std::string name)
        : host_(&host), name_(std::move(name)) {}
    ~ScopedExtension() { release_and_unload(); }

    ScopedExtension(const ScopedExtension&) = delete;
    ScopedExtension& operator=(const ScopedExtension&) = delete;

    ScopedExtension(ScopedExtension&& other) noexcept
        : host_(other.host_), name_(std::move(other.name_)) {
        other.host_ = nullptr;
        other.name_.clear();
    }

    ScopedExtension& operator=(ScopedExtension&& other) noexcept {
        if (this == &other) return *this;
        release_and_unload();
        host_ = other.host_;
        name_ = std::move(other.name_);
        other.host_ = nullptr;
        other.name_.clear();
        return *this;
    }

    void reset() noexcept {
        host_ = nullptr;
        name_.clear();
    }

    explicit operator bool() const noexcept { return host_ != nullptr && !name_.empty(); }

private:
    void release_and_unload() noexcept {
        if (!host_ || name_.empty()) return;
        std::string err;
        (void)host_->unload_extension(name_, err);
        host_ = nullptr;
        name_.clear();
    }

    ExtensionHost* host_ = nullptr;
    std::string name_;
};

}  // namespace vsl::host
