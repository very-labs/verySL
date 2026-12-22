#include "internal.hpp"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <utility>

namespace vsl::window {
using detail::require;
struct Timeline::Body final : blob::Source, std::enable_shared_from_this<Body> {
    struct Segment {
        Number size;
        std::shared_ptr<const std::string> data;
        std::shared_ptr<const Segment> left, right;
    };
    blob::Reader prefix;
    std::vector<std::shared_ptr<const Segment>> levels;
    Number frozen{};
    std::shared_ptr<std::string> tail;
    mutable std::mutex mutex;
    mutable std::map<std::pair<Number, std::size_t>, blob::ByteView> ranges;
    Body(blob::Reader reader, std::string text)
        : prefix(std::move(reader)), tail(std::make_shared<std::string>(std::move(text))) {}
    Body(const Body& old) : std::enable_shared_from_this<Body>(), prefix(old.prefix), levels(old.levels),
                            frozen(old.frozen + old.tail->size()), tail(std::make_shared<std::string>()) {
        if (old.tail->empty()) return;
        // Binary carry keeps the immutable segment tree shallow even for a snapshot per append.
        auto node = std::make_shared<const Segment>(Segment{old.tail->size(), old.tail, {}, {}});
        for (auto& level : levels) {
            if (!level) { level = std::move(node); return; }
            node = std::make_shared<const Segment>(Segment{level->size + node->size, {}, level, node});
            level.reset();
        }
        levels.push_back(std::move(node));
    }
    std::string_view slice(Number offset) const {
        if (offset >= frozen) return std::string_view(*tail).substr(offset - frozen);
        for (auto it = levels.rbegin(); it != levels.rend(); ++it) {
            auto node = it->get();
            if (!node) continue;
            if (offset >= node->size) { offset -= node->size; continue; }
            while (!node->data) {
                if (offset < node->left->size) node = node->left.get();
                else { offset -= node->left->size; node = node->right.get(); }
            }
            return std::string_view(*node->data).substr(offset);
        }
        throw std::out_of_range("invalid text segment");
    }
    void read_at(Number offset, std::span<std::uint8_t> out) const override {
        if (offset < prefix.size()) {
            auto n = static_cast<std::size_t>(std::min<Number>(prefix.size() - offset, out.size()));
            prefix.read_at(offset, out.first(n));
            offset += n;
            out = out.subspan(n);
        }
        while (!out.empty()) {
            auto bytes = slice(offset - prefix.size()).substr(0, out.size());
            std::memcpy(out.data(), bytes.data(), bytes.size());
            offset += bytes.size();
            out = out.subspan(bytes.size());
        }
    }
    std::optional<blob::ByteView> try_view(Number offset, std::size_t count) const override {
        if (offset < prefix.size() && count <= prefix.size() - offset) return prefix.try_view(offset, count);
        if (offset >= prefix.size()) {
            auto bytes = slice(offset - prefix.size());
            if (count <= bytes.size()) return blob::ByteView(shared_from_this(), blob::bytes(bytes).first(count));
        }
        return {};
    }
    std::string_view read_text(Number offset, std::size_t count, Number size) const {
        if (offset > size) throw std::out_of_range("text offset");
        count = static_cast<std::size_t>(std::min<Number>(count, size - offset));
        if (!count) return {};
        if (offset >= prefix.size()) {
            auto bytes = slice(offset - prefix.size());
            if (count <= bytes.size()) return bytes.substr(0, count);
        }
        std::lock_guard lock(mutex);
        auto key = std::pair{offset, count};
        if (auto it = ranges.find(key); it != ranges.end()) return it->second.text();
        std::optional<blob::ByteView> view;
        if (offset < prefix.size() && count <= prefix.size() - offset) view = prefix.try_view(offset, count);
        if (!view) {
            auto data = std::make_shared<Packet>(count);
            read_at(offset, *data);
            view.emplace(data, *data);
        }
        return ranges.emplace(key, std::move(*view)).first->second.text();
    }
};
namespace {
void same(Identity expected, Identity actual) {
    auto status = detail::compare(expected, actual);
    if (status != Status::Applied) throw CursorError(status);
}
}
Cursor Page::before() const {
    return {identity, revision, records.empty() ? coverage.first : records.front().order};
}
Cursor Page::after() const {
    return {identity, revision, records.empty() ? coverage.last : records.back().order};
}
Timeline::Timeline(Identity id, std::size_t history_bytes, std::size_t inline_limit)
    : head_{id}, budget_(history_bytes),
      inline_limit_(std::min(inline_limit, max_packet_bytes - detail::fixed_size - detail::row_size)) {
    require(id.collection && id.epoch);
}
void Timeline::publish(Kind kind, Record row, Number source, Number offset) {
    require(head_.revision != UINT64_MAX && source >= head_.source);
    auto key = row.order;
    auto next = head_;
    row.revision = ++next.revision;
    next.source = source;
    if (kind == Kind::Append) next.tail = key;
    Page change{next.identity, next.revision, next.source, next.tail, {key, key}, {}, kind, offset};
    change.records.push_back(std::move(row));
    auto packet = encode(change);
    auto size = packet->size();
    if (size > budget_) {
        history_.clear();
        bytes_ = 0;
    } else {
        history_.push_back({head_, next, key, std::move(packet)});
        while (bytes_ > budget_ - size) {
            bytes_ -= history_.front().packet->size();
            history_.pop_front();
        }
        bytes_ += size;
    }
    head_ = next;
}
void Timeline::replace(Kind kind, Record& row, std::string text, Number source, blob::Reader prefix) {
    prefix.check_prefix();
    Record next{row.id, row.order, head_.revision + 1, {}};
    if (prefix.size() || text.size() > inline_limit_) {
        next.reference = TextReference{head_.identity, row.id, next.revision, prefix.size() + text.size(),
                                       detail::text_hash(text, prefix.ref().hash)};
        auto replacement = std::make_shared<Body>(std::move(prefix), std::move(text));
        auto [body, inserted] = bodies_.try_emplace(row.id);
        try { publish(kind, next, source); }
        catch (...) { if (inserted) bodies_.erase(body); throw; }
        body->second = std::move(replacement);
    } else {
        next.text = std::move(text);
        publish(kind, next, source);
        if (row.reference) bodies_.erase(row.id);
    }
    row = std::move(next);
}
void Timeline::append(Number id, Number order, std::string text, Number source) {
    insert(id, order, std::move(text), source, {});
}
void Timeline::append_blob(Number id, Number order, blob::Reader reader, Number source) {
    insert(id, order, {}, source, std::move(reader));
}
void Timeline::insert(Number id, Number order, std::string text, Number source, blob::Reader reader) {
    require(id && order > head_.tail);
    auto [it, inserted] = ids_.emplace(id, order);
    require(inserted);
    try {
        auto row = rows_.emplace_hint(rows_.end(), order, Record{id, order, 0, {}});
        replace(Kind::Append, row->second, std::move(text), source, std::move(reader));
    } catch (...) {
        rows_.erase(order);
        ids_.erase(it);
        throw;
    }
}
void Timeline::revise(Number id, std::string text, Number source) {
    replace(Kind::Revise, rows_.at(ids_.at(id)), std::move(text), source);
}
void Timeline::revise_blob(Number id, blob::Reader reader, Number source) {
    replace(Kind::Revise, rows_.at(ids_.at(id)), {}, source, std::move(reader));
}
void Timeline::erase(Number id, Number source) {
    auto it = rows_.find(ids_.at(id));
    require(it != rows_.end());
    publish(Kind::Erase, {id, it->first, 0, {}}, source);
    if (it->second.reference) bodies_.erase(id);
    rows_.erase(it);
}
void Timeline::append_text(Number id, Number offset, std::string_view chunk, Number source) {
    auto& row = rows_.at(ids_.at(id));
    require(head_.revision != UINT64_MAX && source >= head_.source);
    require(offset == (row.reference ? row.reference->bytes : row.text.size()) &&
            !chunk.empty() && chunk.size() <= UINT64_MAX - offset);
    std::string copy(chunk);
    std::shared_ptr<Body> detached;
    Body* body = nullptr;
    if (row.reference) {
        const auto& current = bodies_.at(id);
        if (current.use_count() > 1 || current->tail.use_count() > 1)
            detached = std::make_shared<Body>(*current);
        body = detached ? detached.get() : current.get();
    }
    auto& text = body ? *body->tail : row.text;
    require(copy.size() <= text.max_size() - text.size());
    auto n = text.size() + copy.size();
    if (!row.reference && n > inline_limit_) {
        auto full = row.text;
        full.append(copy);
        replace(Kind::Revise, row, std::move(full), source);
        return;
    }
    if (n > text.capacity()) {
        auto cap = text.capacity();
        text.reserve(std::max(n, cap + std::min(cap / 2, text.max_size() - cap)));
    }
    if (row.reference) {
        TextReference ref{head_.identity, id, head_.revision + 1, offset + copy.size(),
                          detail::text_hash(copy, row.reference->hash)};
        publish(Kind::Revise, {id, row.order, ref.revision, {}, ref}, source);
        if (detached) bodies_.at(id) = std::move(detached);
        body->ranges.clear();
        row.reference = ref;
    } else publish(Kind::AppendText, {id, row.order, 0, copy}, source, offset);
    text.append(copy);
    row.revision = head_.revision;
}
std::string_view Timeline::read_text(Number id, std::size_t offset, std::size_t count) const {
    const auto& row = rows_.at(ids_.at(id));
    if (!row.reference) return std::string_view(row.text).substr(offset, count);
    return bodies_.at(id)->read_text(offset, count, row.reference->bytes);
}
blob::Reader Timeline::text_reader(Number id) const {
    const auto& row = rows_.at(ids_.at(id));
    if (!row.reference) return blob::Reader::memory(row.text);
    const auto& body = bodies_.at(id);
    if (!body->frozen && body->tail->empty()) return body->prefix;
    const auto& ref = *row.reference;
    return {{0, 0, ref.bytes, ref.hash}, body, body->prefix};
}
const Record* Timeline::find(Number id) const {
    auto ix = ids_.find(id);
    if (ix == ids_.end()) return nullptr;
    auto it = rows_.find(ix->second);
    return it == rows_.end() ? nullptr : &it->second;
}
void Timeline::check(Cursor cursor) const {
    same(head_.identity, cursor.identity);
    if (cursor.revision < floor_) throw CursorError(Status::Expired);
    if (cursor.revision > head_.revision || cursor.order > head_.tail) throw CursorError(Status::Conflict);
}
Page Timeline::page(Rows::const_iterator start, Rows::const_iterator end, Range coverage) const {
    Page result{head_.identity, head_.revision, head_.source, head_.tail, coverage, {}};
    for (; start != end; ++start) result.records.push_back(start->second);
    return result;
}
Page Timeline::latest(std::size_t count) const {
    require(count > 0);
    auto it = rows_.end();
    while (count-- && it != rows_.begin()) --it;
    Number first = !head_.tail ? 0 : it == rows_.begin() ? 1 : std::prev(it)->first + 1;
    return page(it, rows_.end(), {first, head_.tail});
}
Page Timeline::before(Cursor cursor, std::size_t count) const {
    check(cursor);
    require(count > 0);
    if (cursor.order <= 1) return page(rows_.end(), rows_.end(), {});
    auto end = rows_.lower_bound(cursor.order);
    auto start = end;
    while (count-- && start != rows_.begin()) --start;
    return page(start, end, {start == rows_.begin() ? 1 : std::prev(start)->first + 1, cursor.order - 1});
}
Page Timeline::after(Cursor cursor, std::size_t count) const {
    check(cursor);
    require(count > 0);
    if (cursor.order == head_.tail) return page(rows_.end(), rows_.end(), {});
    auto start = rows_.upper_bound(cursor.order);
    auto end = start;
    while (count-- && end != rows_.end()) ++end;
    return page(start, end, {cursor.order + 1, end == rows_.end() ? head_.tail : end->first - 1});
}
Page Timeline::around(Number id, std::size_t left, std::size_t right) const {
    auto row = find(id);
    if (!row) throw std::out_of_range("unknown window id");
    return seek(row->order, left, right);
}
Page Timeline::seek(Number key, std::size_t left, std::size_t right) const {
    if (rows_.empty()) return latest(1);
    auto center = rows_.lower_bound(key);
    if (center == rows_.end()) --center;
    auto start = center, end = std::next(center);
    while (left-- && start != rows_.begin()) --start;
    while (right-- && end != rows_.end()) ++end;
    return page(start, end, {start == rows_.begin() ? 1 : std::prev(start)->first + 1,
                             end == rows_.end() ? head_.tail : end->first - 1});
}
Page Timeline::refresh(const Page& old) const {
    check(old.before());
    require(old.kind == Kind::Snapshot && old.coverage.last <= head_.tail);
    detail::validate(old);
    return page(rows_.lower_bound(old.coverage.first), rows_.upper_bound(old.coverage.last), old.coverage);
}
void Timeline::expire_before(Number revision) {
    require(revision >= floor_ && revision <= head_.revision);
    floor_ = revision;
    while (!history_.empty() && history_.front().before.revision < floor_) {
        bytes_ -= history_.front().packet->size();
        history_.pop_front();
    }
}
Subscription Timeline::follow_tail(const Page& p) const {
    same(head_.identity, p.identity);
    if (p.revision > head_.revision) throw CursorError(Status::Conflict);
    return p.position();
}
Batch Timeline::resume(Subscription sub, std::size_t max_bytes, std::size_t max_packets,
                       std::optional<Range> interest) const {
    Batch result;
    result.next = sub;
    result.status = detail::compare(head_.identity, sub.identity);
    if (result.status != Status::Applied) return result;
    if (interest) require(interest->first && interest->first <= interest->last);
    if (sub.revision > head_.revision) { result.status = Status::Conflict; return result; }
    auto diff = head_.revision - sub.revision;
    if (diff > history_.size()) { result.status = Status::Expired; return result; }
    auto i = history_.size() - static_cast<std::size_t>(diff);
    if (sub != (diff ? history_[i].before : head_)) { result.status = Status::Conflict; return result; }
    for (; i < history_.size(); ++i) {
        const auto& event = history_[i];
        auto packet = event.packet;
        if (interest && (event.key < interest->first || event.key > interest->last)) {
            const auto& next = event.after;
            packet = encode({next.identity, next.revision, next.source, next.tail,
                             {event.key, event.key}, {}, Kind::Invalidate});
        }
        if (packet->size() > max_bytes - result.bytes || result.packets.size() >= max_packets) {
            result.has_more = true;
            result.required_bytes = packet->size();
            if (result.packets.empty()) result.status = Status::BudgetExceeded;
            break;
        }
        result.bytes += packet->size();
        result.packets.push_back(std::move(packet));
        result.next = event.after;
    }
    return result;
}
Page Request::fetch(const Timeline& t) const {
    if (cancelled) throw CursorError(Status::Cancelled);
    return forward ? t.after(cursor, count) : t.before(cursor, count);
}
} // namespace vsl::window
