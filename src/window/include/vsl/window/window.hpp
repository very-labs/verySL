#pragma once

#include <vsl/blob/blob.hpp>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vsl::window {
using Number = std::uint64_t;
using Packet = std::vector<std::uint8_t>;
using SharedPacket = std::shared_ptr<const Packet>;
inline constexpr std::size_t max_packet_bytes = 16 * 1024 * 1024;
inline constexpr std::size_t max_packet_items = 262144;

struct Identity {
    Number collection{}, epoch{}, ordering{}, scope{}, baseline{};
    bool operator==(const Identity&) const = default;
};
struct TextReference {
    Identity identity;
    Number id{}, revision{}, bytes{}, hash{};
    bool operator==(const TextReference&) const = default;
};
struct Record {
    Number id{}, order{}, revision{};
    std::string text;
    std::optional<TextReference> reference{};
    bool operator==(const Record&) const = default;
};
struct Range {
    Number first{}, last{};
    bool operator==(const Range&) const = default;
};
struct Cursor {
    Identity identity;
    Number revision{}, order{};
    bool operator==(const Cursor&) const = default;
};
struct Subscription {
    Identity identity;
    Number revision{}, source{}, tail{};
    bool operator==(const Subscription&) const = default;
};
enum class Kind : std::uint8_t { Snapshot, Append, Revise, Erase, AppendText, Invalidate };
enum class Status {
    Applied, Duplicate, Stale, Gap, WrongCollection, WrongEpoch, OrderingChanged,
    ScopeChanged, BaselineChanged, Expired, Conflict, Cancelled, BudgetExceeded
};
struct CursorError : std::invalid_argument {
    explicit CursorError(Status s) : std::invalid_argument("invalid window cursor"), status(s) {}
    Status status;
};
class TextReader {
public:
    static constexpr std::size_t overhead = 96;
    explicit TextReader(TextReference);
    TextReader(TextReference, blob::Writer&);
    Status append(std::span<const std::uint8_t> packet);
    Number offset() const { return writer_ ? written_ : text_.size(); }
    bool complete() const { return offset() == reference_.bytes; }
    std::string_view text() const;
private:
    TextReference reference_;
    std::string text_;
    blob::Writer* writer_{};
    Number written_{}, last_start_{}, last_checksum_{}, hash_ = blob::seed;
};
struct Page {
    Identity identity;
    Number revision{}, source{}, tail{};
    Range coverage{};
    std::vector<Record> records;
    Kind kind = Kind::Snapshot;
    Number offset{};
    Cursor before() const;
    Cursor after() const;
    Subscription position() const { return {identity, revision, source, tail}; }
    bool operator==(const Page&) const = default;
};
SharedPacket encode(const Page&);
Page decode(std::span<const std::uint8_t>);
Number digest(const Page&);

class Decoder {
public:
    std::optional<Page> feed(std::span<const std::uint8_t>& input);
    void reset() { buffer_.clear(); }
    std::size_t buffered() const { return buffer_.size(); }
private:
    Packet buffer_;
};
struct Batch {
    Subscription next;
    std::vector<SharedPacket> packets;
    std::size_t bytes{}, required_bytes{};
    bool has_more{};
    Status status = Status::Applied;
};
class Timeline {
public:
    explicit Timeline(Identity, std::size_t history_bytes = 4 * 1024 * 1024,
                      std::size_t inline_limit = SIZE_MAX);
    void append(Number id, Number order, std::string text, Number source);
    void revise(Number id, std::string text, Number source);
    void append_blob(Number id, Number order, blob::Reader, Number source);
    void revise_blob(Number id, blob::Reader, Number source);
    blob::Reader text_reader(Number id) const;
    void erase(Number id, Number source);
    void append_text(Number id, Number offset, std::string_view chunk, Number source);
    std::string_view read_text(Number id, std::size_t offset, std::size_t count) const;
    SharedPacket read_chunk(const TextReference&, Number offset, std::size_t count) const;
    const Record* find(Number id) const;
    std::size_t size() const { return rows_.size(); }
    std::size_t retained_bytes() const { return bytes_; }
    Page latest(std::size_t count) const;
    Page before(Cursor, std::size_t count) const;
    Page after(Cursor, std::size_t count) const;
    Page around(Number id, std::size_t before_count, std::size_t after_count) const;
    Page seek(Number order, std::size_t before_count, std::size_t after_count) const;
    Page refresh(const Page&) const;
    void expire_before(Number revision);
    Subscription follow_tail() const { return head_; }
    Subscription follow_tail(const Page&) const;
    Batch resume(Subscription, std::size_t max_bytes, std::size_t max_packets,
                 std::optional<Range> interest = {}) const;
private:
    using Rows = std::map<Number, Record>;
    struct Event { Subscription before, after; Number key; SharedPacket packet; };
    Rows rows_;
    std::unordered_map<Number, Number> ids_;
    struct Body;
    std::unordered_map<Number, std::shared_ptr<Body>> bodies_;
    Subscription head_;
    std::deque<Event> history_;
    std::size_t budget_, inline_limit_, bytes_{};
    Number floor_{};
    void check(Cursor) const;
    void publish(Kind, Record, Number source, Number offset = 0);
    void replace(Kind, Record&, std::string, Number source, blob::Reader = {});
    void insert(Number id, Number order, std::string, Number source, blob::Reader);
    Page page(Rows::const_iterator, Rows::const_iterator, Range) const;
};
struct Limits {
    std::size_t records = 1000, bytes = 4 * 1024 * 1024;
};
struct Request {
    Cursor cursor;
    std::size_t count;
    bool forward;
    bool cancelled = false;
    void cancel() { cancelled = true; }
    Page fetch(const Timeline&) const;
};
class Window {
public:
    explicit Window(Identity, Limits = {});
    Status merge(const Page&);
    Status merge(const Request&, const Page&);
    Status reset(const Page&);
    Status reset_authoritative(const Page&, Subscription expected);
    void pin(Number id);
    void unpin();
    void evict(Range);
    std::vector<Range> gaps() const;
    std::vector<Range> ranges() const { return ranges_; }
    bool complete() const;
    Subscription position() const { return head_; }
    const Record* find(Number id) const;
    std::size_t size() const { return rows_.size(); }
    std::size_t resident_bytes() const { return bytes_; }
    const std::map<Number, Record>& records() const & { return rows_; }
    Page snapshot(Range) const;
private:
    Subscription head_;
    Limits limits_;
    bool initialized_{};
    Number anchor_{};
    std::size_t bytes_{};
    std::map<Number, Record> rows_;
    std::map<Number, Number> ids_;
    std::vector<Range> ranges_;
    void cover(Range);
    void prune_ranges();
    void trim();
    void put(const Record&);
    bool agrees(const Page&) const;
    Status reset_page(const Page&, bool authoritative);
};
} // namespace vsl::window
