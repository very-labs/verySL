#include "vsl/storage/persistent.hpp"
#ifdef VSL_STORAGE_BLOBS
#include "vsl/blob/store.hpp"
#include "vsl/blob/extents.hpp"
#include "vsl/blob/chunks.hpp"
#endif
#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <optional>
#include <utility>

namespace vsl::storage {
namespace {
using Bytes = std::span<const u8>;
using live::Delivery;
using live::SyncReason;
void require(bool ok, const char* why) { if (!ok) throw Error(why); }
u64 digest(Bytes data, u64 h = 14695981039346656037ULL) {
    for (u8 c : data) h = (h ^ c) * 1099511628211ULL;
    return h;
}
std::string key(std::string_view prefix, u64 n) {
    std::string k(prefix);
    for (int i = 60; i >= 0; i -= 4) k += "0123456789abcdef"[(n >> i) & 15];
    return k;
}
Packet load(Transaction& tx, std::string_view k) {
    auto value = tx.get(k);
    require(value.has_value(), "missing persistent record");
    return std::move(*value);
}
struct Writer {
    Packet data;
    void put(u64 n) { for (int i = 0; i < 8; ++i, n >>= 8) data.push_back(static_cast<u8>(n)); }
    void put(Ack a) { put(a.stream); put(a.epoch); put(a.revision); put(a.cursor); put(a.hash); }
    void text(std::string_view s) {
        require(s.size() <= 4096, "storage identifier too long");
        put(s.size());
        if (!s.empty()) data.insert(data.end(), s.begin(), s.end());
    }
    void payload(Bytes bytes) { data.insert(data.end(), bytes.begin(), bytes.end()); }
    Packet seal() { put(digest(data)); return std::move(data); }
};
u64 number(Bytes bytes) {
    require(bytes.size() >= 8, "truncated persistent record");
    u64 n = 0;
    for (int i = 7; i >= 0; --i) n = (n << 8) | bytes[i];
    return n;
}
struct Reader {
    Bytes rest;
    explicit Reader(Bytes input) {
        require(input.size() >= 8, "truncated persistent record");
        rest = input.first(input.size()-8);
        require(digest(rest) == number(input.last(8)), "persistent checksum mismatch");
    }
    u64 get() { auto n = number(rest); rest = rest.subspan(8); return n; }
    Ack ack() { return {get(),get(),get(),get(),get()}; }
    std::string text() {
        auto n = get();
        require(n <= 4096 && n <= rest.size(), "invalid persistent identifier");
        std::string result(reinterpret_cast<const char*>(rest.data()), static_cast<size_t>(n));
        rest = rest.subspan(static_cast<size_t>(n));
        return result;
    }
    void finish() { require(rest.empty(), "trailing persistent bytes"); }
};
struct Point {
    Ack ack{};
    u64 seq = 0, cursor = 0, chain = 0;
    bool operator==(const Point&) const = default;
    void write(Writer& w) const { w.put(ack); w.put(seq); w.put(cursor); w.put(chain); }
    static Point read(Reader& r) { return {r.ack(),r.get(),r.get(),r.get()}; }
};
struct Head {
    Point floor, tip, checkpoint;
    u64 bytes = 0, chunks = 0, checkpoint_bytes = 0, generation = 0, receipts = 0, checkpoint_hash = 0;
    u64 checkpoint_slot = 0, receipt_bytes = 0, released_through = 0, retired = 0, oldest = 0;
    bool legacy = false;
    Packet encode(u64 identity) const {
        Writer w;
        w.put(identity); floor.write(w); tip.write(w); checkpoint.write(w);
        w.put(bytes); w.put(chunks); w.put(checkpoint_bytes); w.put(generation); w.put(receipts); w.put(checkpoint_hash);
        w.put(checkpoint_slot); w.put(receipt_bytes); w.put(released_through); w.put(retired); w.put(oldest);
        return w.seal();
    }
    static Head decode(Bytes data, u64 identity) {
        Reader r(data);
        require(r.get() == identity, "storage identity mismatch");
        Head h{Point::read(r),Point::read(r),Point::read(r),r.get(),r.get(),r.get(),r.get(),r.get(),r.get()};
        h.legacy = r.rest.empty();
        if (!h.legacy) {
            h.checkpoint_slot = r.get(); h.receipt_bytes = r.get(); h.released_through = r.get();
            h.retired = r.get(); h.oldest = r.get();
            require(h.checkpoint_slot <= 1 && h.released_through <= h.tip.cursor && h.retired <= h.tip.seq &&
                    h.receipts <= h.tip.seq-h.retired, "invalid journal metadata");
        }
        r.finish();
        require(h.floor.seq <= h.checkpoint.seq && h.checkpoint.seq <= h.tip.seq &&
                (h.chunks || h.checkpoint == h.floor), "invalid journal bounds");
        return h;
    }
};
struct Entry {
    Record record;
    u64 previous, checksum, size;
};
Point successor(const Entry& entry, Point prior) {
    const auto& r = entry.record;
    require(r.before == prior.ack && entry.previous == prior.chain && r.sequence == prior.seq+1 &&
            r.after.stream == r.before.stream, "discontinuous journal");
    if (r.payload.empty()) require(r.after == r.before && r.cursor > prior.cursor, "invalid watermark");
    else require(r.after.cursor == r.cursor && (r.after.epoch > r.before.epoch ||
                 (r.after.epoch == r.before.epoch && r.after.revision > r.before.revision && r.cursor > prior.cursor)),
                 "nonmonotone journal");
    return {r.after, r.sequence, r.cursor, entry.checksum};
}
std::string receipt(std::string_view id) {
    require(id.size() <= 4096, "operation id too long");
    return "op/" + std::string(id);
}
u64 fingerprint(const compose::ChangeSet& changes) {
    return digest(live::encode_frame({0,0,0,0,0,0,0,false,changes}));
}
}

struct Journal::Impl {
    Backend db;
    compose::SharedSchema schema;
    Options options;
    u64 identity = 0, replayed = 0;
    Ack flushed{};
    Head state{};
    bool publisher;
    Impl(Backend store, compose::SharedSchema s, u64 stream, u64 epoch, Options opts)
        : db(std::move(store)), schema(std::move(s)), options(std::move(opts)), publisher(epoch != 0) {
        require(db && schema && stream && options.segment_records && options.limits.bytes >= 96,
                "invalid persistent configuration");
#ifdef VSL_STORAGE_BLOBS
        require(!options.blobs || options.blob_threshold, "invalid external text threshold");
#else
        require(!options.blobs, "external text storage disabled");
#endif
        Writer w;
        w.text("VSLJ1"); w.put(stream); w.put(epoch); w.put(schema->hash()); w.put(schema->base_hash());
        w.text(options.scope.host); w.text(options.scope.user); w.text(options.scope.subscription);
        w.put(options.scope.permission_version); w.put(options.segment_records);
        identity = digest(w.data);
    }
    void guard(Transaction& tx) const {
        require(load(tx, "head") == state.encode(identity), "journal changed, reopen required");
    }
    Packet segment(Point point) const {
        Writer w;
        w.put(identity); point.write(w);
        return w.seal();
    }
    void save(Transaction& tx, Head& h) const {
        require(h.generation != UINT64_MAX, "storage generation exhausted");
        ++h.generation;
        tx.put("head",h.encode(identity));
    }
    Entry entry(Transaction& tx, u64 seq) const {
        auto data = load(tx,key("log/",seq));
        Reader r(data);
        require(r.get() == identity && r.get() == seq, "misplaced journal entry");
        auto previous = r.get();
        Record row{seq,r.get(),r.get(),r.get(),r.ack(),r.ack(),r.text(),{}};
        require(row.schema_hash == schema->hash() && row.base_hash == schema->base_hash() &&
                r.rest.size() <= live::max_frame_bytes, "incompatible journal entry");
        row.payload.assign(r.rest.begin(),r.rest.end());
        return {std::move(row),previous,number(Bytes(data).last(8)),data.size()};
    }
    void read_page(Transaction& tx, JournalPage& page, live::ResumeBudget budget) const {
        while (page.next < state.tip.seq) {
            auto row = entry(tx,page.next+1);
            if (row.size > budget.max_bytes-page.bytes || page.records.size() == budget.max_packets) {
                page.has_more = true;
                page.required_bytes = static_cast<size_t>(row.size);
                break;
            }
            page.bytes += static_cast<size_t>(row.size);
            page.records.push_back(std::move(row.record));
            ++page.next;
        }
    }
    std::optional<Packet> duplicate(Transaction& tx, std::string_view id, u64 cursor, u64 request) const {
        if (id.empty()) return {};
        auto bytes = tx.get(receipt(id));
        if (!bytes) return {};
        Reader r(*bytes);
        require(r.get() == identity && r.text() == id && r.get() == cursor && r.get() == request,
                "operation id reused for different input");
        return Packet(r.rest.begin(),r.rest.end());
    }
    Packet visible(Ack before, u64 seq, u64 size, u64 checksum) const {
        Writer w;
        w.put(identity); w.put(before); w.put(seq); w.put(size); w.put(checksum);
        return w.seal();
    }
    void index_receipt(Transaction& tx, Head& h, std::string_view id, u64 cursor, u64 size) const {
        require(size <= UINT64_MAX-h.receipt_bytes, "receipt storage full");
        if (!h.receipts) h.oldest = cursor;
        h.receipt_bytes += size;
        auto ordinal = h.retired + ++h.receipts;
        Writer w;
        w.put(identity); w.put(ordinal); w.put(cursor); w.text(id);
        tx.put(key("receipt/",ordinal),w.seal());
    }
    struct Receipt { u64 cursor; std::string id; };
    Receipt receipt_at(Transaction& tx, u64 ordinal) const {
        auto data = load(tx,key("receipt/",ordinal));
        Reader r(data);
        require(r.get() == identity && r.get() == ordinal, "misplaced receipt index");
        Receipt row{r.get(),r.text()};
        r.finish();
        return row;
    }
    u64 verify_receipt(Transaction& tx, const Receipt& row) const {
        auto data = load(tx,receipt(row.id));
        Reader r(data);
        require(!row.id.empty() && r.get() == identity && r.text() == row.id && r.get() == row.cursor,
                "invalid receipt index");
        r.get();
        return data.size();
    }
    void recover_receipts(Transaction& tx) {
        if (state.legacy && state.receipts) {
            std::vector<Receipt> rows;
            tx.visit_keys("op/",[&](std::string_view name) {
                auto data = load(tx,name);
                Reader r(data);
                require(r.get() == identity && r.text() == name.substr(3), "invalid legacy receipt");
                rows.push_back({r.get(),std::string(name.substr(3))});
            });
            require(rows.size() == state.receipts, "missing legacy receipts");
            std::sort(rows.begin(),rows.end(),[](const auto& a, const auto& b) { return a.cursor < b.cursor; });
            state.receipts = 0;
            for (const auto& row : rows) index_receipt(tx,state,row.id,row.cursor,verify_receipt(tx,row));
        }
        require(tx.count("receipt/") == state.receipts, "missing receipt index");
        u64 previous = state.released_through, bytes = 0;
        for (u64 i = 0; i < state.receipts; ++i) {
            auto row = receipt_at(tx,state.retired+i+1);
            require(row.cursor > previous && row.cursor <= state.tip.cursor && (i || row.cursor == state.oldest),
                    "invalid receipt order");
            bytes += verify_receipt(tx,row);
            previous = row.cursor;
        }
        require(bytes == state.receipt_bytes && (state.receipts || !state.oldest), "invalid receipt totals");
    }
    void append(Transaction& tx, Head& h, Ack next, u64 cursor, Bytes payload,
                std::string_view id = {}, u64 request = 0) const {
        require(h.tip.seq != UINT64_MAX, "sequence exhausted");
        auto seq = h.tip.seq + 1;
        Writer w;
        w.put(identity); w.put(seq); w.put(h.tip.chain); w.put(cursor); w.put(schema->hash()); w.put(schema->base_hash());
        w.put(h.tip.ack); w.put(next); w.text(id); w.payload(payload);
        auto data = w.seal();
        auto name = key("log/",seq);
        require(!tx.get(name) && data.size() <= UINT64_MAX-h.bytes, "journal slot occupied or full");
        tx.put(name,data);
        if (!id.empty()) {
            Writer op;
            op.put(identity); op.text(id); op.put(cursor); op.put(request); op.payload(payload);
            auto bytes = op.seal();
            tx.put(receipt(id),bytes);
            index_receipt(tx,h,id,cursor,bytes.size());
        }
        if (publisher && !payload.empty())
            tx.put(key("visible/",next.revision),visible(h.tip.ack,seq,payload.size(),number(Bytes(data).last(8))));
        h.tip = {next,seq,cursor,number(Bytes(data).last(8))};
        if (seq % options.segment_records == 0) tx.put(key("segment/",seq),segment(h.tip));
        h.bytes += data.size();
    }
#include "blob_checkpoint.inc"
#include "generation_state.inc"
    void recover(live::Replica& replica) {
        auto restore = [&](Transaction& tx, bool writable) {
            auto head = tx.get("head");
            if (!head) {
                if (!writable) return false;
                require(tx.empty(), "missing journal head");
                state.floor = state.checkpoint = state.tip = {replica.ack(),0,0,identity};
                save(tx,state);
                return true;
            }
            state = Head::decode(*head,identity);
            if (state.legacy && !writable) return false;
            require(tx.count("log/") == state.tip.seq-state.floor.seq && tx.count("op/") == state.receipts &&
                    tx.count(chunk_prefix(state)) == state.chunks, "inconsistent journal row counts");
            recover_receipts(tx);
            if (state.chunks) {
                live::CheckpointReader reader(replica,options.limits);
                resolve(reader);
                verify_checkpoint(tx,&reader);
                auto result = reader.finish(replica);
                require(result.delivery == Delivery::Applied || result.delivery == Delivery::Duplicate, "checkpoint rejected");
            }
            require(replica.ack() == state.checkpoint.ack, "checkpoint head mismatch");
            Point point = state.floor;
            u64 bytes = 0;
            while (point.seq < state.tip.seq) {
                auto e = entry(tx,point.seq+1);
                point = successor(e,point);
                if (point.seq % options.segment_records == 0)
                    require(load(tx,key("segment/",point.seq)) == segment(point), "invalid segment boundary");
                if (publisher && !e.record.payload.empty()) {
                    require(point.ack.revision == e.record.before.revision+1, "invalid visible revision");
                    auto name = key("visible/",point.ack.revision);
                    auto index = visible(e.record.before,point.seq,e.record.payload.size(),point.chain);
                    if (state.legacy) tx.put(name,index);
                    else require(load(tx,name) == index, "invalid visible index");
                }
                if (!e.record.op_id.empty() && point.cursor > state.released_through) {
                    auto op = load(tx,receipt(e.record.op_id));
                    Reader r(op);
                    require(r.get() == identity && r.text() == e.record.op_id && r.get() == point.cursor,
                            "mismatched transaction receipt");
                    r.get();
                    require(std::equal(r.rest.begin(),r.rest.end(),e.record.payload.begin(),e.record.payload.end()),
                            "receipt payload mismatch");
                }
                bytes += e.size;
                if (point.seq == state.checkpoint.seq) require(point == state.checkpoint, "checkpoint chain mismatch");
                if (point.seq <= state.checkpoint.seq) continue;
                if (!e.record.payload.empty()) {
                    auto result = replica.receive_ex(e.record.payload);
                    require(result.delivery == Delivery::Applied && result.current == point.ack, "journal replay rejected");
                }
                ++replayed;
            }
            require(bytes == state.bytes && point == state.tip && replica.ack() == point.ack, "journal tip mismatch");
            require(replica.fits(options.limits), "restored replica exceeds checkpoint budget");
            require(tx.count("visible/") == (publisher ? point.ack.revision-state.floor.ack.revision : 0),
                    "invalid visible index size");
            if (state.legacy) {
                state.legacy = false;
                save(tx,state);
            }
            return true;
        };
        bool recovered = false;
        db->read_transaction([&](Transaction& tx) { recovered = restore(tx,false); });
        if (!recovered) db->transaction([&](Transaction& tx) { restore(tx,true); });
    }
};

Journal::Journal(std::unique_ptr<Impl> impl) : p_(std::move(impl)) {}
Journal::~Journal() = default;
Stats Journal::stats() const {
    auto& h = p_->state;
    return {h.bytes,h.tip.seq-h.floor.seq,h.checkpoint_bytes,h.chunks,p_->replayed,
            h.receipts,h.receipt_bytes,h.oldest,h.released_through};
}
u64 Journal::watermark() const { return p_->state.tip.cursor; }
Ack Journal::durable_ack() const {
    return p_->db->durability() == Durability::Durable ? p_->state.tip.ack : p_->flushed;
}
Ack Journal::flush() {
    p_->db->flush();
    if (p_->db->durability() == Durability::FileCache) p_->flushed = p_->state.tip.ack;
    return durable_ack();
}
#include "generations.inc"
void Journal::rotate(size_t retain, size_t size) {
    const auto width = p_->options.segment_records;
    auto complete = p_->state.tip.seq / width;
    auto end = (complete - std::min<u64>(complete,retain)) * width;
    auto keep = p_->state.tip.seq - end;
    require(keep <= SIZE_MAX, "retention too large");
    checkpoint(size);
    compact(static_cast<size_t>(keep));
}
void Journal::compact(size_t keep) {
    auto h = p_->state;
    require(h.chunks != 0, "checkpoint required for compaction");
    p_->validate(p_->references,true);
    auto target = std::min(h.checkpoint.seq, h.tip.seq-std::min<u64>(h.tip.seq,keep));
    p_->db->transaction([&](Transaction& tx) {
        p_->guard(tx);
        p_->verify_checkpoint(tx);
        while (h.floor.seq < target) {
            auto row = p_->entry(tx,h.floor.seq+1);
            h.floor = successor(row,h.floor);
            if (p_->publisher && !row.record.payload.empty()) tx.erase(key("visible/",h.floor.ack.revision));
            tx.erase(key("log/",h.floor.seq));
            if (h.floor.seq % p_->options.segment_records == 0) tx.erase(key("segment/",h.floor.seq));
            h.bytes -= row.size;
        }
        if (h.floor.seq == h.checkpoint.seq) require(h.floor == h.checkpoint, "checkpoint boundary mismatch");
        p_->save(tx,h);
    });
    p_->state = h;
    p_->db->signal(FaultPoint::AfterCompact);
}
JournalPage Journal::read(u64 after, live::ResumeBudget budget) const {
    JournalPage page;
    auto& h = p_->state;
    page.next = after;
    if (after < h.floor.seq) { page.expired = true; page.next = h.floor.seq; return page; }
    require(after <= h.tip.seq, "journal position ahead of tip");
    p_->db->read_transaction([&](Transaction& tx) {
        p_->guard(tx);
        p_->read_page(tx,page,budget);
    });
    return page;
}

PersistentPublisher::PersistentPublisher(Backend db, compose::SharedSchema schema, u64 stream, u64 epoch, Options opts)
    : Journal(std::make_unique<Impl>(std::move(db),schema,stream,epoch,std::move(opts))),
      publisher_(schema,stream,epoch,0,p_->options.encoding,p_->options.limits) {
    live::Replica recovered(schema,stream);
    require(recovered.receive(publisher_.checkpoint()) == Delivery::Applied, "cannot seed publisher state");
    p_->recover(recovered);
    publisher_.restore(recovered);
}
Packet PersistentPublisher::publish(compose::ChangeSet changes, u64 cursor, std::string_view id) {
    auto h = p_->state;
    const auto request = id.empty() ? 0 : fingerprint(changes);
    require(cursor > h.released_through, "source cursor already released");
    if (cursor <= watermark()) {
        std::optional<Packet> retry;
        p_->db->read_transaction([&](Transaction& tx) {
            p_->guard(tx);
            retry = p_->duplicate(tx,id,cursor,request);
        });
        require(retry.has_value(), "source cursor must increase");
        return std::move(*retry);
    }
    auto persist = [&](const Packet& packet, Ack next) {
        p_->db->transaction([&](Transaction& tx) {
            p_->guard(tx);
            require(!p_->duplicate(tx,id,cursor,request), "unexpected duplicate operation");
            p_->append(tx,h,next,cursor,packet,id,request);
            p_->save(tx,h);
        });
        p_->state = h;
    };
    if (changes.empty()) { persist({},head()); return {}; }
    return publisher_.publish(std::move(changes),cursor,persist);
}
void PersistentPublisher::advance(u64 cursor, std::string_view id) { publish({},cursor,id); }
u64 PersistentPublisher::release_receipts_through(u64 cursor) {
    auto h = p_->state;
    require(cursor >= h.released_through && cursor <= h.tip.cursor, "invalid receipt release cursor");
    p_->db->transaction([&](Transaction& tx) {
        p_->guard(tx);
        if (cursor == h.released_through) return;
        while (h.receipts && h.oldest <= cursor) {
            auto row = p_->receipt_at(tx,h.retired+1);
            require(row.cursor == h.oldest, "receipt cursor mismatch");
            auto size = p_->verify_receipt(tx,row);
            require(size <= h.receipt_bytes, "receipt size mismatch");
            h.receipt_bytes -= size;
            tx.erase(receipt(row.id));
            tx.erase(key("receipt/",++h.retired));
            h.oldest = --h.receipts ? p_->receipt_at(tx,h.retired+1).cursor : 0;
            require(!h.oldest || h.oldest > row.cursor, "invalid receipt order");
        }
        h.released_through = cursor;
        p_->save(tx,h);
    });
    auto count = p_->state.receipts-h.receipts;
    p_->state = h;
    return count;
}
JournalPage PersistentPublisher::read_after_cursor(u64 cursor, live::ResumeBudget budget) const {
    auto lo = p_->state.floor.seq, hi = p_->state.tip.seq;
    JournalPage page;
    if (cursor < p_->state.floor.cursor) {
        JournalPage expired;
        expired.expired = true;
        expired.next = p_->state.floor.cursor;
        return expired;
    }
    p_->db->read_transaction([&](Transaction& tx) {
        p_->guard(tx);
        while (lo < hi) {
            auto mid = lo + (hi-lo)/2 + 1;
            if (p_->entry(tx,mid).record.cursor <= cursor) lo = mid;
            else hi = mid-1;
        }
        page.next = lo;
        p_->read_page(tx,page,budget);
    });
    page.next = page.records.empty() ? cursor : page.records.back().cursor;
    return page;
}
std::vector<Packet> PersistentPublisher::publish_batch(std::vector<Commit> commits) {
    auto staged = publisher_;
    auto h = p_->state;
    std::vector<Packet> result;
    result.reserve(commits.size());
    p_->db->transaction([&](Transaction& tx) {
        p_->guard(tx);
        for (auto& c : commits) {
            require(c.cursor > h.released_through, "source cursor already released");
            auto request = c.op_id.empty() ? 0 : fingerprint(c.changes);
            if (auto prior = p_->duplicate(tx,c.op_id,c.cursor,request)) {
                result.push_back(std::move(*prior));
                continue;
            }
            require(c.cursor > h.tip.cursor, "source cursor must increase");
            auto& bytes = result.emplace_back();
            if (!c.changes.empty()) bytes = staged.publish(std::move(c.changes),c.cursor);
            p_->append(tx,h,staged.head(),c.cursor,bytes,c.op_id,request);
        }
        if (h.tip != p_->state.tip) p_->save(tx,h);
    });
    publisher_ = std::move(staged);
    p_->state = h;
    return result;
}
live::ResumeBatch PersistentPublisher::resume(Ack peer, live::ResumeBudget budget) const {
    live::ResumeBatch out{};
    out.next = peer;
    if (peer == head()) return out;
    if (peer.stream != head().stream) out.reason = SyncReason::WrongStream;
    else if (!peer.epoch) out.reason = SyncReason::CheckpointRequired;
    else if (peer.epoch != head().epoch) out.reason = SyncReason::EpochMismatch;
    else if (peer.revision >= head().revision) out.reason = SyncReason::Diverged;
    else if (peer.revision < p_->state.floor.ack.revision) out.reason = SyncReason::HistoryExpired;
    else p_->db->read_transaction([&](Transaction& tx) {
        p_->guard(tx);
        auto limit = std::min(budget.max_packets,p_->options.max_resume_records);
        while (out.next.revision < head().revision) {
            auto revision = out.next.revision+1;
            auto index = load(tx,key("visible/",revision));
            Reader info(index);
            require(info.get() == p_->identity, "wrong visible index identity");
            if (info.ack() != out.next) { out.reason = SyncReason::BaseMismatch; return; }
            auto seq = info.get(), size = info.get(), checksum = info.get();
            info.finish();
            require(seq > p_->state.floor.seq && seq <= p_->state.tip.seq && size && size <= live::max_frame_bytes,
                    "invalid visible index bounds");
            if (out.packets.size() == limit || size > budget.max_bytes-out.bytes) {
                out.has_more = true;
                out.required_bytes = static_cast<size_t>(size);
                if (out.packets.empty()) out.reason = SyncReason::BudgetExceeded;
                return;
            }
            auto entry = p_->entry(tx,seq);
            auto& r = entry.record;
            require(r.before == out.next && r.after.revision == revision && r.payload.size() == size &&
                    entry.checksum == checksum, "visible index mismatch");
            out.bytes += r.payload.size();
            out.packets.push_back(std::make_shared<const Packet>(std::move(r.payload)));
            out.next = r.after;
        }
    });
    return out;
}

PersistentReplica::PersistentReplica(Backend db, compose::SharedSchema schema, u64 stream, Options opts)
    : Journal(std::make_unique<Impl>(std::move(db),schema,stream,0,std::move(opts))), replica_(schema,stream) {
    p_->recover(replica_);
    received_ = ack();
}
live::ReceiveResult PersistentReplica::receive(Bytes bytes) {
    auto staged = replica_;
    auto result = staged.receive_ex(bytes);
    if (result.delivery != Delivery::Applied) return result;
    received_ = result.current;
    if (!staged.fits(p_->options.limits)) return {Delivery::Resync,SyncReason::BudgetExceeded,ack()};
    auto h = p_->state;
    p_->db->transaction([&](Transaction& tx) {
        p_->guard(tx);
        p_->append(tx,h,result.current,result.current.cursor,bytes);
        p_->save(tx,h);
    });
    replica_ = std::move(staged);
    p_->state = h;
    return result;
}
live::CheckpointReader PersistentReplica::reader() const { return live::CheckpointReader(replica_,p_->options.limits); }
live::ReceiveResult PersistentReplica::install(live::CheckpointReader& incoming) {
    auto staged = replica_;
    auto result = incoming.finish(staged);
    if (result.delivery != Delivery::Applied) return result;
    received_ = result.current;
    if (!staged.fits(p_->options.limits)) return {Delivery::Resync,SyncReason::BudgetExceeded,ack()};
    auto h = p_->state;
    Impl::References refs;
    p_->db->transaction([&](Transaction& tx) {
        p_->guard(tx);
        while (h.floor.seq < h.tip.seq) {
            tx.erase(key("log/",++h.floor.seq));
            if (h.floor.seq % p_->options.segment_records == 0) tx.erase(key("segment/",h.floor.seq));
        }
        require(h.tip.seq != UINT64_MAX, "sequence exhausted");
        h.tip = h.floor = {result.current,h.tip.seq+1,result.current.cursor,p_->identity};
        h.bytes = 0;
        p_->snapshot(tx,h,staged.begin_checkpoint(),65536,refs);
        p_->save(tx,h);
    });
    cancel_checkpoint();
    p_->references = std::move(refs);
    replica_ = std::move(staged);
    p_->state = h;
    return result;
}
}
