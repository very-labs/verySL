#include "vsl/wire/model_view.hpp"
#include <type_traits>

namespace vsl::wire {

namespace {
template<class Owner> struct Snapshot {
    Owner owner;
    VslbView view;
    explicit Snapshot(Owner data) : owner(std::move(data)), view(VslbView::open_verified(bytes())) {}
    std::span<const u8> bytes() const {
        if constexpr (std::is_same_v<Owner, MmapFile>) return owner.bytes();
        else return owner;
    }
};
}

FrozenModel::FrozenModel(const Model& model, const EncodeOptions& options)
    : FrozenModel(encode(model, options)) {}

FrozenModel::FrozenModel(std::vector<u8> bytes) {
    auto data = std::make_shared<Snapshot<std::vector<u8>>>(std::move(bytes));
    bytes_ = {data, &data->owner};
    view_ = {data, &data->view};
}

MappedModel::MappedModel(const std::string& path) {
    auto data = std::make_shared<Snapshot<MmapFile>>(MmapFile::open(path));
    view_ = {data, &data->view};
}

u32 ModelView::child_count(u32 parent) const {
    if (model_) {
        if (!parent) return static_cast<u32>(model_->root_entries.size());
        return static_cast<u32>(model_->container_entries(model_->body_container_of(parent)).size());
    }
    if (!parent) return view_->root_entry_count();
    return view_->container_entry_count(view_->tail_body_container(view_->entry_tail(parent)));
}

u32 ModelView::child_at(u32 parent, u32 index) const {
    if (model_) {
        const auto ids = parent ? model_->container_entries(model_->body_container_of(parent))
                                : std::span<const u32>(model_->root_entries);
        return index < ids.size() ? ids[index] : 0;
    }
    if (!parent) return index < view_->root_entry_count() ? view_->root_entry_id(index) : 0;
    return view_->container_entry_at(view_->tail_body_container(view_->entry_tail(parent)), index);
}

u32 ModelView::find_child(u32 parent, std::string_view leaf) const {
    const auto count = child_count(parent);
    for (u32 i = 0; i < count; ++i) {
        const auto id = child_at(parent, i);
        if (name(id) == leaf) return id;
    }
    return 0;
}

std::string_view ModelView::name(u32 entry) const {
    if (view_) return view_->entry_name(entry);
    if (!entry || entry >= model_->entries.size()) return {};
    const auto head = model_->entries[entry].head;
    if (!head || head >= model_->refs.size()) return {};
    const auto& ref = model_->refs[head];
    const auto end = u64(ref.parts_off) + ref.parts_cnt;
    if (!ref.parts_cnt || end > model_->chld.size()) return {};
    const auto part = model_->chld[end-1];
    return part < model_->parts.size() ? model_->str(model_->parts[part].name) : std::string_view{};
}

std::optional<ValueRec> ModelView::value(u32 entry) const {
    if (model_) {
        auto id = model_->value_of_entry(entry);
        if (!id || id >= model_->values.size()) return {};
        auto result = model_->values[id];
        result.span = 0;
        return result;
    }
    auto id = view_->entry_value_id(entry);
    if (!id || id > view_->value_count()) return {};
    return ValueRec{view_->value_payload(id), 0, static_cast<ValueKind>(view_->value_kind(id))};
}

std::string_view ModelView::str(u32 id) const {
    return model_ ? model_->str(id) : view_->string_at(id);
}

} // namespace vsl::wire
