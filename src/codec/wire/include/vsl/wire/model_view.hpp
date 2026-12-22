#pragma once
#include "vsl/wire/vslb.hpp"
#include <memory>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vsl::wire {

class ModelView {
public:
    // Borrow a live model. IDs and strings are local to this view.
    explicit ModelView(const Model& model) : model_(&model) {}
    ModelView(const Model&&) = delete;
    u32 child_count(u32 parent = 0) const;
    u32 child_at(u32 parent, u32 index) const;
    u32 metadata_decl_count() const {
        return model_ ? static_cast<u32>(model_->metadata_decls.size()) : view_->metadata_decl_count();
    }
    u32 metadata_decl_id(u32 index) const {
        if (!model_) return view_->metadata_decl_id(index);
        return index < model_->metadata_decls.size() ? model_->metadata_decls[index] : kNullId;
    }
    u32 find_child(u32 parent, std::string_view leaf) const;
    std::string_view name(u32 entry) const;
    std::optional<ValueRec> value(u32 entry) const;
    std::string_view str(u32 id) const;

private:
    friend class FrozenModel;
    friend class MappedModel;
    explicit ModelView(std::shared_ptr<const VslbView> view) : view_(std::move(view)) {}
    const Model* model_ = nullptr;
    std::shared_ptr<const VslbView> view_;
};

// Borrows names from the retained view. A borrowed Model must remain unchanged.
class ChildIndex {
public:
    ChildIndex(ModelView view, u32 parent) : view_(view) {
        auto count = view_.child_count(parent);
        entries_.reserve(count);
        for (u32 i = 0; i < count; ++i) {
            auto id = view_.child_at(parent,i);
            entries_.try_emplace(view_.name(id),id);
        }
    }
    u32 find(std::string_view leaf) const {
        auto it = entries_.find(leaf);
        return it == entries_.end() ? 0 : it->second;
    }
    const ModelView& view() const { return view_; }
private:
    ModelView view_;
    std::unordered_map<std::string_view,u32> entries_;
};

class FrozenModel {
public:
    explicit FrozenModel(const Model& model, const EncodeOptions& options = {});
    explicit FrozenModel(std::vector<u8> bytes);
    ModelView view() const { return ModelView(view_); }
    std::span<const u8> bytes() const & { return *bytes_; }
    std::span<const u8> bytes() const && = delete;
private:
    std::shared_ptr<const std::vector<u8>> bytes_;
    std::shared_ptr<const VslbView> view_;
};

class MappedModel {
public:
    explicit MappedModel(const std::string& path);
    ModelView view() const { return ModelView(view_); }
private:
    std::shared_ptr<const VslbView> view_;
};

} // namespace vsl::wire
