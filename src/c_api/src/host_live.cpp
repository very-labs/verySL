#include "document_internal.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {
using namespace vsl::abi;
struct Field {
    uint64_t slot;
    std::string address;
    uint32_t kind;
};
struct Layout {
    std::vector<Field> fields;
    std::unordered_map<uint64_t, size_t> positions;
};

bool scalar(uint32_t kind) {
    return kind == VSL_VALUE_INT || kind == VSL_VALUE_FLOAT || kind == VSL_VALUE_STRING;
}

struct Descendants {
    struct Level { uint32_t parent, index, count, body; };
    const vsl_document* doc;
    std::array<Level, 64> path;
    size_t depth = 1;

    Descendants(const vsl_document* d, const vsl_entry_info& root) : doc(d) {
        path[0] = {root.id, 0, root.child_count, root.body_kind};
    }

    vsl_status next(vsl_entry_info& item) {
        while (depth && path[depth-1].index == path[depth-1].count) --depth;
        if (!depth) {
            item = {};
            return VSL_STATUS_OK;
        }
        auto& level = path[depth-1];
        const auto& api = document_api();
        uint32_t id{};
        if (auto s = api.child_at(doc, level.parent, level.index++, &id)) return s;
        if (auto s = api.read(doc, id, &item)) return s;
        if ((item.name.size || level.body == VSL_BODY_OBJECT) && !has_local_head(*doc, id))
            return VSL_STATUS_UNSUPPORTED;
        if (item.value_kind == VSL_VALUE_CONTAINER) {
            if (item.body_kind != VSL_BODY_OBJECT && item.body_kind != VSL_BODY_LIST) return VSL_STATUS_UNSUPPORTED;
            if (item.child_count) {
                if (depth == path.size()) return VSL_STATUS_RANGE;
                path[depth++] = {id, 0, item.child_count, item.body_kind};
            }
        } else if (!scalar(item.value_kind)) return VSL_STATUS_UNSUPPORTED;
        return VSL_STATUS_OK;
    }
};

vsl_status match(const vsl_document* doc, const vsl_entry_info& root, uint32_t kind) {
    if (scalar(kind)) return root.value_kind == kind ? VSL_STATUS_OK : VSL_STATUS_TYPE;
    const auto body = kind == VSL_HOST_OBJECT ? VSL_BODY_OBJECT : VSL_BODY_LIST;
    if (root.value_kind != VSL_VALUE_CONTAINER || root.body_kind != body) return VSL_STATUS_TYPE;
    Descendants cursor(doc, root);
    vsl_entry_info child{};
    do {
        if (auto s = cursor.next(child)) return s;
    } while (child.id);
    return VSL_STATUS_OK;
}

struct Snapshot {
    std::shared_ptr<const Layout> layout;
    std::unique_ptr<vsl_document, decltype(vsl_document_api::release)> doc{nullptr, document_api().release};
    std::vector<vsl_entry_info> entries;

    vsl_status load(vsl_document* input, size_t& failed) {
        const auto& api = document_api();
        if (auto s = api.retain(input)) return s;
        doc.reset(input);
        entries.resize(layout->fields.size());
        for (size_t i = 0; i < entries.size(); ++i) {
            failed = i;
            const auto& f = layout->fields[i];
            vsl_string address{f.address.data(), f.address.size()};
            vsl_entry_id id{};
            if (auto s = api.find(input, &address, &id)) return s;
            if (auto s = api.read(input, id, &entries[i])) return s;
            if (auto s = match(input, entries[i], f.kind)) return s;
        }
        failed = SIZE_MAX;
        return VSL_STATUS_OK;
    }
};
using Frame = std::shared_ptr<const Snapshot>;
struct State {
    std::mutex mutex;
    uint64_t generation = 1;
    Frame current;
};

bool equal_bytes(vsl_string x, vsl_string y) {
    return x.size == y.size && (!x.size || !std::memcmp(x.data, y.data, x.size));
}

bool same_value(const vsl_entry_info& a, const vsl_entry_info& b) {
    if (a.value_kind != b.value_kind) return false;
    if (a.value_kind == VSL_VALUE_CONTAINER) return a.body_kind == b.body_kind && a.child_count == b.child_count;
    if (a.value_kind == VSL_VALUE_INT) return a.int_value == b.int_value;
    if (a.value_kind == VSL_VALUE_FLOAT)
        return std::bit_cast<uint64_t>(a.float_value) == std::bit_cast<uint64_t>(b.float_value);
    return equal_bytes(a.string_value, b.string_value);
}

bool same(const Snapshot& before, const Snapshot& after, size_t i) {
    const auto& a = before.entries[i];
    const auto& b = after.entries[i];
    if (!same_value(a, b)) return false;
    if (!a.child_count || (before.doc == after.doc && a.id == b.id)) return true;
    Descendants left(before.doc.get(), a), right(after.doc.get(), b);
    vsl_entry_info x{}, y{};
    for (;;) {
        if (left.next(x) || right.next(y)) return false;
        if (!x.id || !y.id) return x.id == y.id;
        if (!equal_bytes(x.name, y.name) || !same_value(x, y)) return false;
    }
}
}

struct vsl_bound {
    Frame frame;
    std::vector<uint64_t> changes;
    vsl_bound(Frame current, const Frame& previous) : frame(std::move(current)) {
        for (size_t i = 0; i < frame->entries.size(); ++i)
            if (!previous || !same(*previous, *frame, i))
                changes.push_back(frame->layout->fields[i].slot);
    }
};
struct vsl_channel { std::shared_ptr<State> state; };
struct vsl_subscription {
    std::shared_ptr<State> state;
    Frame previous;
};

namespace {
vsl_status VSL_CALL bind_fields(vsl_document* doc, const vsl_host_field* fields, size_t n,
                                vsl_bound** out, size_t* failed) noexcept {
    size_t index = SIZE_MAX;
    auto status = output(out, [&]() -> vsl_status {
        if (!doc || !fields || !n) return VSL_STATUS_ARGUMENT;
        if (n > PTRDIFF_MAX / sizeof(*fields)) return VSL_STATUS_RANGE;
        auto layout = std::make_shared<Layout>();
        for (size_t i = 0; i < n; ++i) {
            index = i;
            const auto& [slot, address, kind] = fields[i];
            if (!address.data || !address.size || address.size > UINT32_MAX || address.data[0] != '/' ||
                std::memchr(address.data, 0, address.size)) return VSL_STATUS_ARGUMENT;
            if (!scalar(kind) && kind != VSL_HOST_OBJECT && kind != VSL_HOST_LIST)
                return VSL_STATUS_UNSUPPORTED;
            if (!layout->positions.emplace(slot, i).second) return VSL_STATUS_CONFLICT;
            layout->fields.push_back({slot, {address.data, address.size}, kind});
        }
        index = SIZE_MAX;
        auto frame = std::make_shared<Snapshot>();
        frame->layout = std::move(layout);
        if (auto s = frame->load(doc, index)) return s;
        *out = new vsl_bound(std::move(frame), {});
        return VSL_STATUS_OK;
    });
    if (failed) *failed = index;
    return status;
}
void VSL_CALL drop(vsl_bound* b) noexcept { delete b; }
vsl_status VSL_CALL read_field(const vsl_bound* b, uint64_t slot, vsl_entry_info* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = {};
    if (!b) return out->status = VSL_STATUS_ARGUMENT;
    const auto& positions = b->frame->layout->positions;
    auto it = positions.find(slot);
    if (it == positions.end()) return out->status = VSL_STATUS_NOT_FOUND;
    *out = b->frame->entries[it->second];
    return VSL_STATUS_OK;
}
vsl_status VSL_CALL document(const vsl_bound* b, vsl_document** out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = nullptr;
    if (!b) return VSL_STATUS_ARGUMENT;
    auto* doc = b->frame->doc.get();
    if (auto s = document_api().retain(doc)) return s;
    *out = doc;
    return VSL_STATUS_OK;
}
vsl_status VSL_CALL changes(const vsl_bound* b, size_t* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = b ? b->changes.size() : 0;
    return b ? VSL_STATUS_OK : VSL_STATUS_ARGUMENT;
}
vsl_status VSL_CALL changed_at(const vsl_bound* b, size_t index, uint64_t* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = 0;
    if (!b) return VSL_STATUS_ARGUMENT;
    if (index >= b->changes.size()) return VSL_STATUS_RANGE;
    *out = b->changes[index];
    return VSL_STATUS_OK;
}
vsl_status VSL_CALL create(const vsl_bound* initial, vsl_channel** out) noexcept {
    return output(out, [&]() -> vsl_status {
        if (!initial) return VSL_STATUS_ARGUMENT;
        auto state = std::make_shared<State>();
        state->current = initial->frame;
        *out = new vsl_channel{std::move(state)};
        return VSL_STATUS_OK;
    });
}
void VSL_CALL close_channel(vsl_channel* c) noexcept { delete c; }
vsl_status VSL_CALL update(vsl_channel* c, uint64_t expected, vsl_document* doc,
                           uint64_t* generation, size_t* failed) noexcept {
    if (failed) *failed = SIZE_MAX;
    if (!generation) return VSL_STATUS_ARGUMENT;
    *generation = 0;
    if (!c || !doc) return VSL_STATUS_ARGUMENT;
    return guarded([&]() -> vsl_status {
        auto& state = *c->state;
        auto next = std::make_shared<Snapshot>();
        {
            std::lock_guard lock(state.mutex);
            *generation = state.generation;
            if (expected != state.generation) return VSL_STATUS_CONFLICT;
            if (expected == UINT64_MAX) return VSL_STATUS_RANGE;
            next->layout = state.current->layout;
        }
        size_t index = SIZE_MAX;
        if (auto s = next->load(doc, index)) {
            if (failed) *failed = index;
            return s;
        }
        Frame candidate = std::move(next);
        std::lock_guard lock(state.mutex);
        *generation = state.generation;
        if (expected != state.generation) return VSL_STATUS_CONFLICT;
        state.current.swap(candidate);
        *generation = ++state.generation;
        return VSL_STATUS_OK;
    });
}
vsl_status VSL_CALL subscribe(const vsl_channel* c, vsl_subscription** out) noexcept {
    return output(out, [&]() -> vsl_status {
        if (!c) return VSL_STATUS_ARGUMENT;
        *out = new vsl_subscription{c->state, {}};
        return VSL_STATUS_OK;
    });
}
void VSL_CALL unsubscribe(vsl_subscription* s) noexcept { delete s; }
vsl_status VSL_CALL poll(vsl_subscription* sub, uint64_t* generation, vsl_bound** out) noexcept {
    if (generation) *generation = 0;
    return output(out, [&]() -> vsl_status {
        if (!sub || !generation) return VSL_STATUS_ARGUMENT;
        Frame current;
        {
            std::lock_guard lock(sub->state->mutex);
            current = sub->state->current;
            *generation = sub->state->generation;
        }
        if (current == sub->previous) return VSL_STATUS_NOT_FOUND;
        *out = new vsl_bound(current, sub->previous);
        sub->previous.swap(current);
        return VSL_STATUS_OK;
    });
}
}

const vsl_host_api& vsl::abi::host_api() noexcept {
    static constexpr vsl_host_api table = {
        {sizeof(table), VSL_API_MAJOR, VSL_API_MINOR, VSL_MODULE_HOST}, bind_fields, drop, read_field, document, changes, changed_at
    };
    return table;
}
const vsl_live_api& vsl::abi::live_api() noexcept {
    static constexpr vsl_live_api table = {
        {sizeof(table), VSL_API_MAJOR, VSL_API_MINOR, VSL_MODULE_LIVE}, create, close_channel, update, subscribe, unsubscribe, poll
    };
    return table;
}
