#include "vsl/window/window.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <future>
#include <iostream>
#include <optional>
#include <random>
#include <source_location>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace vsl::window;
namespace {
constexpr Identity id{1, 2, 3, 4, 5};
void check(bool ok, std::source_location loc = std::source_location::current()) {
    if (!ok) throw std::runtime_error("window invariant failed at line " + std::to_string(loc.line()));
}
template<class F> void rejected(F f) {
    try { f(); }
    catch (const std::invalid_argument&) { return; }
    throw std::runtime_error("accepted invalid input");
}
void apply(Window& w, const Batch& b) {
    check(b.status == Status::Applied);
    for (auto& packet : b.packets) check(w.merge(decode(*packet)) == Status::Applied);
    check(w.position() == b.next);
}
void transport() {
    Timeline t(id);
    t.append(7, 11, std::string("A\0B", 3), 100);
    auto page = t.latest(1);
    auto packet = encode(page);
    check((*packet)[3] == '1' && packet->size() == 140);
    check(decode(*packet) == page);
    Decoder decoder;
    for (auto byte : *packet) {
        std::span<const std::uint8_t> input(&byte, 1);
        auto decoded = decoder.feed(input);
        check(input.empty());
        if (decoded) check(*decoded == page);
    }
    check(decoder.buffered() == 0);
    auto stream = *packet;
    stream.insert(stream.end(), packet->begin(), packet->end());
    std::span<const std::uint8_t> input(stream);
    check(decoder.feed(input) == page && input.size() == packet->size());
    check(decoder.feed(input) == page && input.empty());
    rejected([&] { decode(stream); });
    for (std::size_t n = 0; n < packet->size(); ++n) {
        rejected([&] { decode(std::span(*packet).first(n)); });
        auto bad = *packet;
        bad[n] ^= 1;
        rejected([&] { decode(bad); });
    }
    std::fill(stream.begin() + 4, stream.begin() + 8, 255);
    input = stream;
    rejected([&] { decoder.feed(input); });
    check(!decoder.buffered());
    auto sub = t.follow_tail(page);
    t.revise(7, std::string(48000, 'x'), 101);
    auto blocked = t.resume(sub, 16384, 1);
    check(blocked.status == Status::BudgetExceeded && blocked.next == sub && blocked.required_bytes > 16384);
    auto batch = t.resume(sub, 49152, 1);
    check(batch.bytes == blocked.required_bytes && batch.packets.size() == 1);
    input = *batch.packets.front();
    while (!input.empty()) {
        auto piece = input.first(std::min<std::size_t>(16384, input.size()));
        input = input.subspan(piece.size());
        auto page_part = decoder.feed(piece);
        check(piece.empty() && (input.empty() == page_part.has_value()));
    }
    page.records.push_back(page.records[0]);
    rejected([&] { encode(page); });
}
void versions() {
    Timeline t(id, 300);
    auto empty = t.latest(10);
    Window w(id);
    check(w.merge(empty) == Status::Applied && w.complete());
    t.append(7, 5, "body", 100);
    apply(w, t.resume(w.position(), 16384, 1));
    auto page = t.latest(1);
    check(w.complete() && w.snapshot({1,5}) == page);
    for (auto [other, reason] : std::vector<std::pair<Identity, Status>>{
            {{9,2,3,4,5}, Status::WrongCollection}, {{1,9,3,4,5}, Status::WrongEpoch},
            {{1,2,9,4,5}, Status::OrderingChanged}, {{1,2,3,9,5}, Status::ScopeChanged},
            {{1,2,3,4,9}, Status::BaselineChanged}}) {
        auto wrong = page;
        wrong.identity = other;
        check(w.merge(wrong) == reason && t.resume(wrong.position(), 1, 1).status == reason);
        try { t.before(wrong.before(), 10); check(false); }
        catch (const CursorError& e) { check(e.status == reason); }
    }
    rejected([&] { t.append(7, 6, "", 110); });
    rejected([&] { t.append(8, 5, "", 110); });
    rejected([&] { t.append(8, 6, "", 99); });
    check(t.follow_tail() == page.position() && !t.find(8));
    t.append(8, 6, "ok", 100);
    t.expire_before(2);
    try { t.after(page.after(), 1); check(false); }
    catch (const CursorError& e) { check(e.status == Status::Expired); }
    check(t.resume(w.position(), 500, 3).status == Status::Expired);
    check(w.reset(t.latest(3)) == Status::Applied && w.complete());
    auto held = w.position();
    t.revise(8, "X", 200);
    auto packet = t.resume(held, 16384, 1).packets.front();
    for (Number i = 0; i < 10; ++i) t.revise(8, std::to_string(i), 201 + i);
    check(t.retained_bytes() <= 300 && t.resume(held, 16384, 1).status == Status::Expired);
    check(decode(*packet).records.front().text == "X");
    auto latest = t.latest(10);
    check(w.merge(latest) == Status::Gap && w.reset(latest) == Status::Applied);
    check(w.reset(page) == Status::Stale && w.find(8)->text == "9");
    auto bad = latest;
    bad.records.back().text = "diverged";
    check(w.merge(bad) == Status::Conflict && w.find(8)->text == "9");
    check(w.reset(bad) == Status::Conflict && w.snapshot(latest.coverage) == latest);
    auto missing = latest;
    missing.records.pop_back();
    check(w.reset(missing) == Status::Conflict);
    auto extra = latest;
    extra.records.insert(extra.records.begin(), Record{123, 1, 1, "unexpected"});
    check(w.reset(extra) == Status::Conflict);
    auto moved = latest;
    ++moved.tail;
    check(w.reset(moved) == Status::Conflict);
    check(w.reset_authoritative(moved, w.position()) == Status::Conflict);
    check(w.reset_authoritative(page, w.position()) == Status::Stale);
    check(w.reset_authoritative(bad, page.position()) == Status::Conflict);
    check(w.snapshot(latest.coverage) == latest);
    check(w.reset_authoritative(bad, w.position()) == Status::Applied && w.find(8)->text == "diverged");
    check(w.reset_authoritative(latest, w.position()) == Status::Applied);
    check(w.reset(t.latest(1)) == Status::Applied && w.size() == 1);
    check(w.merge(latest) == Status::Applied);
    auto sub = w.position();
    ++sub.source;
    check(t.resume(sub, 16384, 1).status == Status::Conflict);
    t.append(9, UINT64_MAX, "last", 300);
    apply(w, t.resume(w.position(), 16384, 1));
    check(w.complete() && w.snapshot({1, UINT64_MAX}) == t.latest(10));
    check(t.after(t.latest(1).after(), 2).records.empty());
    w.evict({UINT64_MAX, UINT64_MAX});
    check(!w.complete() && w.gaps().back().first == UINT64_MAX);
}
void texts() {
    Timeline t(id);
    t.append(20, 2, "", 10);
    Window w(id);
    auto start = t.latest(1);
    check(w.merge(start) == Status::Applied);
    t.append_text(20, 0, "\xe4", 11);
    t.append_text(20, 1, "\xb8\xad", 13);
    auto batch = t.resume(w.position(), 49152, 3);
    check(w.merge(decode(*batch.packets.back())) == Status::Gap);
    apply(w, batch);
    check(w.merge(decode(*batch.packets.back())) == Status::Duplicate);
    auto divergent = decode(*batch.packets.back());
    divergent.records.front().text = "xx";
    check(w.merge(divergent) == Status::Conflict);
    check(w.find(20)->text == "\xe4\xb8\xad" && t.read_text(20, 1, 2) == "\xb8\xad");
    rejected([&] { t.append_text(20, 1, "bad", 14); });
    t.append_text(20, 3, std::string(65536, 'q'), 20);
    auto b = t.resume(w.position(), 100000, 2);
    auto corrupt = decode(*b.packets[0]);
    ++corrupt.offset;
    check(w.merge(corrupt) == Status::Conflict && w.find(20)->text.size() == 3);
    apply(w, b);
    check(w.find(20)->text == t.read_text(20, 0, 100000));
    t.revise(20, "final", 22);
    apply(w, t.resume(w.position(), 16384, 1));
    check(w.find(20)->text == "final" && w.merge(start) == Status::Stale);
    t.revise(20, "", 23);
    apply(w, t.resume(w.position(), 16384, 1));
    check(w.find(20)->text.empty());
}
void references() {
    Timeline t(id, 16384, 3);
    Window w(id);
    t.append(1, 1, "abc", 1);
    check(w.merge(t.latest(1)) == Status::Applied && !w.find(1)->reference);
    t.append_text(1, 3, std::string("\0d", 2), 2);
    apply(w, t.resume(w.position(), 512, 1));
    auto ref = w.find(1)->reference.value();
    check(ref.bytes == 5 && w.find(1)->text.empty());
    auto first = t.read_chunk(ref, 0, 3), last = t.read_chunk(ref, 3, 3);
    TextReader reader(ref);
    rejected([&] { reader.text(); });
    rejected([&] { t.read_chunk(ref, 0, 0); });
    rejected([&] { t.read_chunk(ref, 5, 1); });
    rejected([&] { t.read_chunk(ref, 0, max_packet_bytes); });
    check(reader.append(*last) == Status::Gap && reader.offset() == 0);
    for (std::size_t i = 0; i < first->size(); ++i) {
        auto corrupt = *first;
        corrupt[i] ^= 1;
        check(reader.append(corrupt) == Status::Conflict && reader.offset() == 0);
        check(reader.append(std::span(*first).first(i)) == Status::Conflict);
    }
    check(reader.append(*first) == Status::Applied && reader.append(*first) == Status::Duplicate);
    auto bad = t.latest(1);
    ++bad.records.front().reference->hash;
    check(w.reset(bad) == Status::Conflict);
    ++bad.records.front().reference->revision;
    rejected([&] { encode(bad); });
    t.append_text(1, 5, "xyz", 3);
    auto next = t.resume(w.position(), 512, 1);
    apply(w, next);
    auto delta = decode(*next.packets.front());
    check(w.merge(delta) == Status::Duplicate);
    ++delta.records.front().reference->hash;
    check(w.merge(delta) == Status::Conflict);
    auto updated = w.find(1)->reference.value();
    rejected([&] { t.read_chunk(ref, 3, 2); });
    check(reader.append(*t.read_chunk(updated, 3, 2)) == Status::Conflict && reader.offset() == 3);
    check(reader.append(*last) == Status::Applied && reader.complete());
    check(reader.text() == std::string_view("abc\0d", 5));
    auto other = updated;
    ++other.identity.scope;
    rejected([&] { t.read_chunk(other, 0, 1); });
    check(TextReader(other).append(*t.read_chunk(updated, 0, 1)) == Status::ScopeChanged);
    TextReader current(updated);
    auto forged = *t.read_chunk(updated, 0, 8);
    forged[forged.size() - 9] ^= 1;
    Number h = 14695981039346656037ULL;
    for (auto b : std::span(forged).first(forged.size() - 8)) h = (h ^ b) * 1099511628211ULL;
    for (unsigned i = 0; i < 8; ++i) forged[forged.size() - 8 + i] = static_cast<std::uint8_t>(h >> (8 * i));
    check(current.append(forged) == Status::Conflict && !current.offset());
    check(current.append(*t.read_chunk(updated, 0, 8)) == Status::Applied && current.complete());
    check(current.text() == t.read_text(1, 0, 8));
    t.append(2, 2, "ab", 4);
    apply(w, t.resume(w.position(), 512, 1));
    auto mixed = encode(w.snapshot({1, 2}));
    check((*mixed)[3] == '2' && decode(*mixed) == t.latest(2));
    Decoder decoder;
    std::span<const std::uint8_t> input(*mixed);
    auto start = input.first(10);
    input = input.subspan(10);
    check(!decoder.feed(start) && decoder.feed(input) == t.latest(2));
    rejected([&] { t.revise(1, "bad source", 1); });
    check(t.read_text(1, 0, 8) == current.text());
    t.revise(1, "ok", 5);
    apply(w, t.resume(w.position(), 512, 1));
    check(!w.find(1)->reference && w.find(1)->text == "ok");
    rejected([&] { t.read_chunk(updated, 0, 1); });
    t.revise(1, "again", 6);
    apply(w, t.resume(w.position(), 512, 1));
    auto removed = w.find(1)->reference.value();
    t.erase(1, 7);
    apply(w, t.resume(w.position(), 512, 1));
    rejected([&] { t.read_chunk(removed, 0, 1); });
    check(!w.find(1));
}
void recover_body(std::size_t mib) {
    constexpr std::size_t unit = 1024 * 1024;
    Timeline t(id, 0);
    if (mib == 32) {
        t.append(7, 1, "", 1);
        for (std::size_t i = 0; i < mib; ++i) t.append_text(7, i * unit, std::string(unit, char(i)), i + 2);
    } else t.append(7, 1, std::string(mib * unit, 'x'), 1);
    auto packet = encode(t.latest(1));
    Window cold(id, {1, 1024});
    check(packet->size() == 153 && cold.merge(decode(*packet)) == Status::Applied && cold.complete());
    auto ref = cold.find(7)->reference.value();
    check(ref.bytes == mib * unit && cold.resident_bytes() <= 1024);
    TextReader receiver(ref);
    while (!receiver.complete()) {
        auto block = t.read_chunk(ref, receiver.offset(), 48 * 1024 - TextReader::overhead);
        check(block->size() <= 48 * 1024 && receiver.append(*block) == Status::Applied);
    }
    check(receiver.text() == t.read_text(7, 0, mib * unit));
}
void budgets() {
    Timeline t(id);
    for (Number i = 1; i <= 100; ++i) t.append(1000 + i, 10 * i, "abc", i);
    Window tiny(id, {0, 0});
    check(tiny.merge(t.latest(5)) == Status::BudgetExceeded && !tiny.size());
    Window w(id, {5, 2048});
    check(w.merge(t.latest(20)) == Status::Applied && w.size() == 5);
    check(w.find(1100) && w.find(1096) && !w.find(1095));
    w.pin(1096);
    check(w.merge(t.around(1096, 10, 4)) == Status::Applied);
    check(w.find(1096) && w.find(1095) && w.find(1097) && w.size() <= 5);
    auto cursor = t.around(1096, 1, 1).before();
    Request request{cursor, 10, false};
    auto prefetch = request.fetch(t);
    request.cancel();
    check(w.merge(request, prefetch) == Status::Cancelled);
    rejected([&] { request.fetch(t); });
    t.revise(1096, std::string(3000, 'x'), 102);
    apply(w, t.resume(w.position(), 16384, 1));
    check(!w.find(1096) && w.resident_bytes() <= 2048);
    w.unpin();
    t.append(2000, 1100, "new", 103);
    auto filtered = t.resume(w.position(), 16384, 1, Range{1, 1000});
    check(decode(*filtered.packets[0]).kind == Kind::Invalidate);
    apply(w, filtered);
    check(!w.find(2000) && w.gaps().back().last == 1100);
    check(w.merge(t.latest(1)) == Status::Applied && w.find(2000));
    check(w.resident_bytes() <= 2048);
}
void sparse_oracle() {
    Timeline t(id);
    Window w(id, {30, 8192});
    std::minstd_rand rng(44);
    Number key = 0;
    check(w.merge(t.latest(1)) == Status::Applied);
    for (Number i = 1; i <= 3000; ++i) {
        Number target = rng() % i + 1;
        auto row = t.find(target);
        if (!row || rng() % 2) {
            key += 1 + rng() % 20;
            t.append(i, key, std::to_string(key), i);
        } else if (rng() % 2) t.erase(target, i);
        else t.revise(target, std::to_string(i), i);
        auto interest = rng() % 2 ? std::optional<Range>{{1, key / 2 + 1}} : std::nullopt;
        apply(w, t.resume(w.position(), 16384, 1, interest));
        if (w.size() && rng() % 3 == 0) w.pin(w.records().begin()->second.id);
        if (rng() % 4 == 0) w.unpin();
        auto p = t.seek(1 + rng() % key, rng() % 40, rng() % 40);
        auto status = w.merge(p);
        check(status == Status::Applied || status == Status::Duplicate);
        if (rng() % 2) w.evict({p.coverage.first, p.coverage.first + rng() % 50});
        check(w.size() <= 30 && w.resident_bytes() <= 8192);
        std::size_t n = 0;
        for (auto range : w.ranges()) {
            auto loaded = w.snapshot(range);
            check(loaded == t.refresh(loaded));
            n += loaded.records.size();
        }
        check(w.size() == n);
    }
}
void million() {
    constexpr Number count = 1000000, base = 2000000;
    Timeline t(id);
    std::vector<Record> oracle(1);
    oracle.reserve(count + 110);
    auto append = [&](Number i) {
        auto text = std::to_string(i);
        t.append(base + i, i, text, i * 10);
        oracle.push_back({base + i, i, t.follow_tail().revision, text});
    };
    auto verify = [&](const Window& w) {
        check(w.position() == t.follow_tail());
        auto ranges = w.ranges();
        std::size_t n = 0;
        for (auto range : ranges) {
            for (Number i = range.first; i <= range.last; ++i) {
                const auto& row = oracle.at(i);
                if (!row.id) { check(!w.find(base + i)); continue; }
                check(w.find(row.id) && *w.find(row.id) == row);
                ++n;
            }
        }
        check(n == w.size());
    };
    for (Number i = 1; i <= count; ++i) append(i);
    auto first = t.latest(50);
    auto sub = t.follow_tail(first);
    check(first.records.size() == 50 && first.before().order == count - 49 && first.tail == count);
    Window w(id, {6000, 2 * 1024 * 1024}), peer(id, {100, 65536});
    append(count + 1);
    check(w.merge(decode(*encode(first))) == Status::Applied && w.size() == 50);
    check(!w.complete() && w.gaps() == std::vector<Range>{{1, count - 50}});
    auto older = t.before(first.before(), 50);
    check(w.merge(older) == Status::Gap);
    apply(w, t.resume(sub, 16384, 5));
    verify(w);
    auto mid = t.around(base + count / 2, 24, 25);
    check(mid == t.seek(count / 2, 24, 25));
    check(peer.merge(mid) == Status::Applied && peer.size() == 50);
    auto cursor = first.before();
    auto receiver = [&](Window& replica) {
        auto batch = t.resume(replica.position(), 16384, 1);
        apply(replica, batch);
        return batch.packets.front();
    };
    for (Number i = 0; i < 100; ++i) {
        auto request = Request{cursor, 50, false};
        auto page = request.fetch(t);
        check(page.records.size() == 50 && page.after().order + 1 == cursor.order);
        auto anchored = *w.find(base + cursor.order);
        w.pin(anchored.id);
        append(count + 2 + i);
        auto peer_receive = std::async(std::launch::async, [&] { return receiver(peer); });
        auto packet = receiver(w);
        check(peer_receive.get() == packet);
        check(w.merge(request, page) == Status::Stale);
        page = t.refresh(page);
        check(w.merge(request, page) == Status::Applied && w.merge(page) == Status::Duplicate);
        check(*w.find(anchored.id) == anchored);
        cursor = page.before();
        verify(w); verify(peer);
    }
    check(w.size() == 5151 && peer.size() == 100 && peer.resident_bytes() <= 65536);
    auto delayed = t.around(base + 500000, 30, 30);
    auto overlap = t.around(base + 500010, 30, 30);
    check(w.merge(overlap) == Status::Applied && w.merge(delayed) == Status::Applied);
    check(w.ranges().size() == 2 && w.gaps().size() == 2);
    verify(w);
    auto forward = Request{overlap.after(), 10, true};
    check(w.merge(forward, forward.fetch(t)) == Status::Applied);
    for (Number i = 0; i < 10; ++i) {
        t.revise(base + 500000, std::to_string(i), (count + 102) * 10 + i);
        oracle[500000] = {base + 500000, 500000, t.follow_tail().revision, std::to_string(i)};
    }
    t.erase(base + 500001, (count + 103) * 10);
    oracle[500001] = {};
    rejected([&] { t.append(base + 500001, count + 200, "reuse", (count + 200) * 10); });
    while (w.position() != t.follow_tail()) apply(w, t.resume(w.position(), 16384, 3));
    check(w.merge(delayed) == Status::Stale && !w.find(base + 500001) && w.find(base + 500000)->text == "9");
    verify(w);
    w.evict(delayed.coverage);
    check(!w.find(base + 500000) && w.merge(t.refresh(delayed)) == Status::Applied);
    verify(w);
    auto loaded = w.snapshot(delayed.coverage);
    check(digest(loaded) == digest(t.refresh(delayed)));
    check(w.reset(t.latest(50)) == Status::Applied && w.size() == 50);
    verify(w);
}
}
int main() {
    transport();
    versions();
    texts();
    references();
    recover_body(32);
    recover_body(128);
    budgets();
    sparse_oracle();
    million();
    std::cout << "Window tests passed\n";
}
