#pragma once
#include "vsl/blob/blob.hpp"
#include "vsl/compose/schema.hpp"
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include "vsl/compose/detail/pages.hpp"

namespace vsl::live { class Publisher; class Replica; class CheckpointWriter; class CheckpointReader; }
namespace vsl::compose {
class ComposedView;
class EditLayer {
public:
    explicit EditLayer(wire::ModelView base);
    explicit EditLayer(SharedSchema);
    EditLayer(const EditLayer&) = default;
    EditLayer& operator=(const EditLayer&);
    EditLayer(EditLayer&&) noexcept = default;
    EditLayer& operator=(EditLayer&&) noexcept = default;
    SharedSchema schema() const { return schema_; }
    void apply(const ChangeSet&, std::optional<u64> expected_hash = {});
    ChangeSet snapshot() const;
    wire::ModelView base() const { return schema_->base(); }
    u64 hash() const { return hash_; }
    ComposedView view() const &;
    ComposedView view() const && = delete;
    Scalar get(u64 id, std::string_view field) const;
    void set_text(u64 id, std::string_view field, blob::Reader);
    blob::Reader text_reader(u64 id, std::string_view field) const;
    size_t text_size(u64 id, std::string_view field) const;
    std::string read_text(u64 id, std::string_view field, size_t offset, size_t count) const;
    std::vector<u64> ids(std::string_view list) const;
private:
    friend class live::Publisher;
    friend class live::Replica;
    friend class live::CheckpointWriter;
    friend class live::CheckpointReader;
    struct Budget {
        size_t bytes = 96, items = 0;
        u64 row_names = 0;
        void list(std::string_view, bool add);
    };
    void commit(const ChangeSet&, const std::function<void(u64, Budget)>& before_publish,
                size_t max_record_bytes = SIZE_MAX, const blob::Reader* external = nullptr);
    struct Slot {
        const TypeDescriptor* type = nullptr;
        const std::string* list = nullptr;
    };
    detail::Pages<std::pair<u64,Slot>,128> index_;
    struct Text {
        struct Node;
        struct Body;
        struct Source;
        std::shared_ptr<const Body> body;
        std::shared_ptr<const std::string> tail;
        size_t size = 0;
        u64 hash = blob::seed;
        Text() = default;
        explicit Text(const blob::Reader&);
        std::weak_ptr<const void> origin() const;
        blob::Reader reader() const;
        void copy(size_t offset, std::span<u8>) const;
        void append(std::string_view);
        std::string read(size_t offset, size_t count) const;
    };
    using Stored = std::variant<i64,double,Text>;
    static Stored store(const Scalar&);
    static Scalar materialize(const Stored&);
    const Stored* lookup(u64, const FieldDescriptor&) const;
    const FieldDescriptor& descriptor(u64, std::string_view) const;
    using Fields = std::vector<std::pair<u32, Stored>>;
    struct Row {
        const TypeDescriptor* type = nullptr;
        std::string list;
        Fields edits;
        const Schema* schema = nullptr;
        u64 digest(u64 id) const;
        void account(Budget&, bool add, size_t max_record_bytes = SIZE_MAX) const;
    };
    SharedSchema schema_;
    detail::Pages<std::pair<u64,std::shared_ptr<const Fields>>,64> overrides_;
    struct Order : detail::Pages<u64,256> {
        std::shared_ptr<const std::string> name;
    };
    detail::Pages<std::pair<std::string,Order>,32> lists_;
    Budget budget_;
    u64 hash_ = 0;
};

class ComposedView {
public:
    explicit ComposedView(const EditLayer& layer) : layer_(&layer) {}
    ComposedView(const EditLayer&&) = delete;
    Scalar get(u64 id, std::string_view field) const { return current().get(id, field); }
    blob::Reader text_reader(u64 id, std::string_view field) const { return current().text_reader(id,field); }
    size_t text_size(u64 id, std::string_view field) const { return current().text_size(id,field); }
    std::string read_text(u64 id, std::string_view field, size_t offset, size_t count = SIZE_MAX) const {
        return current().read_text(id,field,offset,count);
    }
    std::vector<u64> ids(std::string_view name) const { return current().ids(name); }
    u64 hash() const { return current().hash(); }
private:
    friend class live::Publisher;
    explicit ComposedView(const std::shared_ptr<EditLayer>& source) : source_(&source) {}
    const EditLayer& current() const { return source_ ? **source_ : *layer_; }
    const EditLayer* layer_ = nullptr;
    const std::shared_ptr<EditLayer>* source_ = nullptr;
};
inline ComposedView EditLayer::view() const & { return ComposedView(*this); }
} // namespace vsl::compose
