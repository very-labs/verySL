#pragma once

#include "vsl/rules/pipeline.hpp"

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vsl::rules {

/// Read-only view of one lowered node handed to a compile operator.
struct CompileOpInput {
    const Model* model = nullptr;
    const profile::ProfileIndex* profile = nullptr;
    const sema::SemaResult* sema = nullptr;
    const RuleContext* ctx = nullptr;
    const sema::GraphNode* node = nullptr;
    std::string target;  // backend target name
};

struct CompileOpResult {
    /// False when no operator claimed the node; the caller then falls back.
    bool handled = false;
    std::string target_op;
    std::vector<std::pair<std::string, std::string>> params;
    std::vector<RuleDiag> diags;
};

/// Runtime-registered lowering operator.
///
/// Complements the declarative `.vsl` `Binding` (which is data) with a
/// procedural operator that a Host can register, hot-swap and order by
/// priority. Registration is by stable `id()`, and unregistering by the same
/// id keeps the registry deterministic.
class ICompileOp {
public:
    virtual ~ICompileOp() = default;
    virtual std::string id() const = 0;
    virtual int priority() const { return 100; }  // lower runs first; ties broken by id()
    virtual bool matches(const CompileOpInput& in) const = 0;
    virtual CompileOpResult apply(const CompileOpInput& in) const = 0;
};

class CompileOpRegistry {
public:
    void register_op(std::shared_ptr<ICompileOp> op);
    bool unregister_op(std::string_view id);
    u64 generation() const { return generation_; }
    const std::vector<std::shared_ptr<ICompileOp>>& ops() const { return ops_; }

    /// First operator (in priority order) that both matches and handles the node.
    /// `handled == false` means no operator claimed it.
    CompileOpResult lower(const CompileOpInput& in) const;

private:
    std::vector<std::shared_ptr<ICompileOp>> ops_;
    u64 generation_ = 1;
};

}  // namespace vsl::rules
