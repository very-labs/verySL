#include "internal.hpp"

#include <algorithm>
#include <iterator>
#include <utility>

namespace vsl::window {
using detail::require;
namespace {
std::size_t cost(const Record& record) {
    // Charge both tree nodes, a split range and spare range capacity per record.
    return sizeof(Record) + 3 * sizeof(Number) + 10 * sizeof(void*) + 4 * sizeof(Range) + record.text.capacity() + 1;
}
bool contains(const std::vector<Range>& ranges, Range r) {
    auto it = std::lower_bound(ranges.begin(), ranges.end(), r.first,
                               [](Range a, Number b) { return a.last < b; });
    return it != ranges.end() && it->first <= r.first && r.last <= it->last;
}
}
Window::Window(Identity id, Limits limits) : head_{id}, limits_(limits) {
    require(id.collection && id.epoch);
}
const Record* Window::find(Number id) const {
    auto it = ids_.find(id);
    return it == ids_.end() ? nullptr : &rows_.at(it->second);
}
void Window::pin(Number id) { anchor_ = ids_.at(id); }
void Window::unpin() { anchor_ = 0; }
void Window::cover(Range range) {
    if (!range.first) return;
    auto it = std::lower_bound(ranges_.begin(), ranges_.end(), range.first - 1,
                               [](Range r, Number n) { return r.last < n; });
    auto start = it;
    while (it != ranges_.end() && it->first - 1 <= range.last) {
        range.first = std::min(range.first, it->first);
        range.last = std::max(range.last, it->last);
        ++it;
    }
    ranges_.insert(ranges_.erase(start, it), range);
}
void Window::evict(Range range) {
    require(range.first <= range.last);
    auto it = rows_.lower_bound(range.first);
    while (it != rows_.end() && it->first <= range.last) {
        bytes_ -= cost(it->second);
        ids_.erase(it->second.id);
        it = rows_.erase(it);
    }
    auto pos = std::lower_bound(ranges_.begin(), ranges_.end(), range.first,
                                [](Range r, Number n) { return r.last < n; });
    if (pos == ranges_.end() || pos->first > range.last) return;
    auto start = pos;
    auto left = start->first;
    while (pos != ranges_.end() && pos->first <= range.last) ++pos;
    auto right = std::prev(pos)->last;
    pos = ranges_.erase(start, pos);
    if (left < range.first) pos = std::next(ranges_.insert(pos, {left, range.first - 1}));
    if (right > range.last) ranges_.insert(pos, {range.last + 1, right});
    prune_ranges();
}
void Window::prune_ranges() {
    if (ranges_.size() > rows_.size() + 1) {
        std::erase_if(ranges_, [&](Range r) {
            auto row = rows_.lower_bound(r.first);
            return row == rows_.end() || row->first > r.last;
        });
    }
    if (ranges_.capacity() / 4 > ranges_.size() + 1) ranges_.shrink_to_fit();
}
void Window::trim() {
    while (!rows_.empty() && (rows_.size() > limits_.records || bytes_ > limits_.bytes)) {
        auto left = rows_.begin()->first, right = rows_.rbegin()->first;
        auto center = anchor_ ? std::clamp(anchor_, left, right) : right;
        auto key = center - left >= right - center ? left : right;
        evict({key, key});
    }
}
void Window::put(const Record& row) {
    auto [pos, inserted] = rows_.try_emplace(row.order, row);
    if (inserted) {
        try { ids_.emplace(row.id, row.order); }
        catch (...) { rows_.erase(pos); throw; }
    } else {
        auto old = cost(pos->second);
        pos->second = Record(row);
        bytes_ -= old;
    }
    bytes_ += cost(pos->second);
    trim();
}
Status Window::merge(const Request& request, const Page& page) {
    if (request.cancelled) return Status::Cancelled;
    if (page.kind != Kind::Snapshot || request.cursor.identity != page.identity ||
        page.revision < request.cursor.revision || page.records.size() > request.count) return Status::Conflict;
    if (page.coverage.first && (request.forward ? page.coverage.first - 1 != request.cursor.order
                                               : page.coverage.last != request.cursor.order - 1)) return Status::Conflict;
    return merge(page);
}
Status Window::reset(const Page& page) {
    return reset_page(page, false);
}
Status Window::reset_authoritative(const Page& page, Subscription expected) {
    if (expected != head_) return Status::Conflict;
    return reset_page(page, true);
}
Status Window::reset_page(const Page& page, bool authoritative) {
    auto identity = detail::compare(head_.identity, page.identity);
    if (identity != Status::Applied) return identity;
    if (page.kind != Kind::Snapshot) return Status::Conflict;
    detail::validate(page);
    if (initialized_ && page.revision == head_.revision &&
        (page.position() != head_ || (!authoritative && !agrees(page)))) return Status::Conflict;
    if (initialized_ && (page.revision < head_.revision || page.source < head_.source || page.tail < head_.tail))
        return Status::Stale;
    Window next(head_.identity, limits_);
    auto status = next.merge(page);
    if (status == Status::Applied) *this = std::move(next);
    return status;
}
bool Window::agrees(const Page& p) const {
    auto existing = rows_.lower_bound(p.coverage.first);
    for (const auto& row : p.records) {
        if (existing != rows_.end() && existing->first < row.order) return false;
        if (existing != rows_.end() && existing->first == row.order) {
            if (existing->second != row) return false;
            ++existing;
        } else if (ids_.contains(row.id) || contains(ranges_, {row.order, row.order})) return false;
    }
    return existing == rows_.end() || existing->first > p.coverage.last;
}
Status Window::merge(const Page& p) {
    auto status = detail::compare(head_.identity, p.identity);
    if (status != Status::Applied) return status;
    detail::validate(p);
    if (p.revision < head_.revision) return Status::Stale;
    if (p.revision == head_.revision && p.position() != head_) return Status::Conflict;
    if (p.kind == Kind::Snapshot) {
        if (initialized_ && p.revision > head_.revision) return Status::Gap;
        if (!agrees(p)) return Status::Conflict;
        if (initialized_ && (!p.coverage.first || contains(ranges_, p.coverage))) return Status::Duplicate;
        if ((!limits_.records && !p.records.empty()) || std::any_of(p.records.begin(), p.records.end(),
            [&](const Record& r) { return cost(r) > limits_.bytes; })) return Status::BudgetExceeded;
        auto first = p.coverage.first;
        for (const auto& row : p.records) {
            cover({first, row.order});
            if (!rows_.contains(row.order)) put(row);
            if (row.order == UINT64_MAX) { first = 0; break; }
            first = row.order + 1;
        }
        if (first && first <= p.coverage.last) cover({first, p.coverage.last});
        prune_ranges();
        head_ = p.position();
        initialized_ = true;
        return Status::Applied;
    }
    if (!initialized_) return Status::Gap;
    if (p.revision == head_.revision) {
        if (p.kind == Kind::Invalidate || !contains(ranges_, p.coverage)) return Status::Duplicate;
        const auto& r = p.records.front();
        auto row = rows_.find(r.order);
        if (p.kind == Kind::Erase) return row == rows_.end() ? Status::Duplicate : Status::Conflict;
        if (row == rows_.end() || row->second.id != r.id || row->second.revision != r.revision)
            return Status::Conflict;
        const auto& text = row->second.text;
        if (p.kind == Kind::AppendText)
            return text.size() == p.offset + r.text.size() && text.ends_with(r.text) ? Status::Duplicate : Status::Conflict;
        return row->second == r ? Status::Duplicate : Status::Conflict;
    }
    if (p.revision != head_.revision + 1) return Status::Gap;
    if (p.source < head_.source || p.tail < head_.tail) return Status::Conflict;
    auto key = p.coverage.first;
    if (p.kind == Kind::Invalidate) {
        if (p.tail > head_.tail && key != p.tail) return Status::Conflict;
        evict(p.coverage);
    } else {
        const auto& r = p.records.front();
        auto row = rows_.find(key);
        auto known = find(r.id);
        if (known && known->order != key) return Status::Conflict;
        if (p.kind == Kind::Append) {
            if (key <= head_.tail) return Status::Conflict;
            if (limits_.records && cost(r) <= limits_.bytes) {
                cover({head_.tail + 1, key});
                put(r);
            }
        } else {
            if (p.tail != head_.tail) return Status::Conflict;
            if (row == rows_.end()) {
                if (contains(ranges_, {key, key})) return Status::Conflict;
            } else {
                if (row->second.id != r.id) return Status::Conflict;
                if (p.kind == Kind::Erase) {
                    bytes_ -= cost(row->second);
                    rows_.erase(row);
                    ids_.erase(r.id);
                    prune_ranges();
                } else if (p.kind == Kind::Revise) {
                    if (cost(r) > limits_.bytes) evict(p.coverage);
                    else put(r);
                } else {
                    auto& dst = row->second;
                    if (dst.reference || p.offset != dst.text.size()) return Status::Conflict;
                    auto old = cost(dst);
                    auto fixed = old - dst.text.capacity();
                    if (fixed > limits_.bytes || dst.text.size() > limits_.bytes - fixed ||
                        r.text.size() > limits_.bytes - fixed - dst.text.size()) {
                        evict(p.coverage);
                    } else {
                        dst.text.append(r.text);
                        dst.revision = p.revision;
                        bytes_ = bytes_ - old + cost(dst);
                        trim();
                    }
                }
            }
        }
    }
    head_ = p.position();
    return Status::Applied;
}
std::vector<Range> Window::gaps() const {
    std::vector<Range> result;
    Number last = 0;
    for (auto range : ranges_) {
        if (range.first - 1 > last) result.push_back({last + 1, range.first - 1});
        last = range.last;
    }
    if (last < head_.tail) result.push_back({last + 1, head_.tail});
    return result;
}
bool Window::complete() const {
    return initialized_ && (!head_.tail || contains(ranges_, {1, head_.tail}));
}
Page Window::snapshot(Range range) const {
    require(initialized_ && range.first <= range.last &&
            ((range.first && contains(ranges_, range)) || (!range.first && !range.last && !head_.tail)));
    Page p{head_.identity, head_.revision, head_.source, head_.tail, range, {}};
    for (auto it = rows_.lower_bound(range.first); it != rows_.end() && it->first <= range.last; ++it)
        p.records.push_back(it->second);
    return p;
}
} // namespace vsl::window
