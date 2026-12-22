#include "vsl/rules/compile_ops.hpp"

#include <algorithm>

namespace vsl::rules {

void CompileOpRegistry::register_op(std::shared_ptr<ICompileOp> op) {
    if (!op) return;
    bool replaced = false;
    for (auto& existing : ops_) {
        if (existing->id() == op->id()) {
            existing = std::move(op);
            replaced = true;
            break;
        }
    }
    if (!replaced) ops_.push_back(std::move(op));
    std::stable_sort(ops_.begin(), ops_.end(),
                     [](const std::shared_ptr<ICompileOp>& a,
                        const std::shared_ptr<ICompileOp>& b) {
                         if (a->priority() != b->priority()) return a->priority() < b->priority();
                         return a->id() < b->id();
                     });
    ++generation_;
}

bool CompileOpRegistry::unregister_op(std::string_view id) {
    auto it = std::find_if(ops_.begin(), ops_.end(),
                           [&](const std::shared_ptr<ICompileOp>& o) { return o->id() == id; });
    if (it == ops_.end()) return false;
    ops_.erase(it);
    ++generation_;
    return true;
}

CompileOpResult CompileOpRegistry::lower(const CompileOpInput& in) const {
    CompileOpResult out;
    if (!in.node) return out;
    for (const auto& op : ops_) {
        if (!op->matches(in)) continue;
        CompileOpResult r = op->apply(in);
        if (!r.handled) continue;
        return r;
    }
    return out;
}

}  // namespace vsl::rules
