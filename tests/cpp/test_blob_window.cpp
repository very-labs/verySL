#include <vsl/blob/blob.hpp>
#include <vsl/window/window.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {
using namespace vsl::window;
namespace blob = vsl::blob;
constexpr Identity identity{42, 1, 2, 3, 4};
void check(bool ok) {
    if (!ok) throw std::runtime_error("blob window test failed");
}
template<class Fn> void rejected(Fn fn) {
    try { fn(); } catch (const std::exception&) { return; }
    throw std::runtime_error("expected window rejection");
}
struct Zeros final : blob::Source {
    mutable Number total{};
    mutable std::size_t largest{};
    void read_at(Number, std::span<std::uint8_t> out) const override {
        total += out.size();
        largest = std::max(largest, out.size());
        std::fill(out.begin(), out.end(), 0);
    }
};
struct Views final : blob::Source {
    mutable Number total{}, last{};
    void read_at(Number, std::span<std::uint8_t>) const override { throw std::logic_error("view expected"); }
    std::optional<blob::ByteView> try_view(Number offset, std::size_t count) const override {
        check(count <= 512);
        total += count;
        last = offset;
        auto data = std::make_shared<Packet>(count);
        return blob::ByteView(data, *data);
    }
};
Number zero_hash(Number n) {
    auto result = blob::seed;
    for (Number base = 1099511628211ULL; n; n >>= 1, base *= base)
        if (n & 1) result *= base;
    return result;
}
struct Sink final : blob::Writer {
    Number count{}, hash = blob::seed;
    std::size_t largest{};
    void append(blob::Bytes bytes) override {
        hash = blob::hash(bytes, hash);
        count += bytes.size();
        largest = std::max(largest, bytes.size());
    }
    Number size() const noexcept override { return count; }
    blob::Reader finish() override { throw std::logic_error("verification sink only"); }
};
void sparse() {
    constexpr Number n = (Number{1} << 33) + 3;
    auto zero = std::make_shared<Zeros>();
    Timeline t(identity);
    t.append_blob(1, 1, {{7, 5, n, zero_hash(n)}, zero}, 1);
    auto start = t.follow_tail();
    auto old = t.find(1)->reference.value();
    auto page = decode(*encode(t.latest(1)));
    check(page.records.front().reference == old && old.bytes == n);
    t.append_text(1, n, "tail", 2);
    auto delta = decode(*t.resume(start, 512, 1).packets.at(0));
    auto ref = delta.records.at(0).reference.value();
    check(ref.bytes == n + 4 && ref.hash == blob::hash(blob::bytes("tail"), old.hash));
    rejected([&] { t.read_chunk(old, 0, 1); });
    rejected([&] { t.append_text(1, n, "extra", 3); });
    rejected([&] { t.revise_blob(1, blob::Reader::memory("new"), 1); });
    check(!zero->total && t.find(1)->reference == ref);
    auto reader = t.text_reader(1);
    check(!reader.try_view(n - 1, 3));
    auto tail = reader.try_view(n, 4).value();
    auto bytes = t.read_chunk(ref, n - 2, 20);
    check(bytes->size() == TextReader::overhead + 6 && zero->total == 2);
    check(reader.read(n - 2, 6) == std::string_view("\0\0tail", 6) && zero->total == 4);
    t.append_text(1, n + 4, "!", 3);
    check(t.text_reader(1).read(n, 5) == "tail!" && reader.read(n, 4) == "tail");
    t.erase(1, 4);
    rejected([&] { t.append_blob(1, 2, blob::Reader::memory("reuse"), 5); });
    check(tail.text() == "tail" && reader.read(n, 4) == "tail" && zero->total == 4);
    auto views = std::make_shared<Views>();
    t.append_blob(2, 2, {{8, 1, n, zero_hash(n)}, views}, 5);
    auto first = t.read_text(2, 0, 512);
    auto second = t.read_text(2, 65536, 17);
    check(t.read_text(2, 0, 512).data() == first.data() && first == std::string(512, '\0'));
    check(second == std::string(17, '\0') && views->total == 529 && views->last == 65536);
    t.append_blob(3, 3, {{9, 1, n, zero_hash(n)}, zero}, 6);
    auto copy = t.read_text(3, 100, 12);
    check(t.read_text(3, 999, 7).size() == 7 && t.read_text(3, 100, 12).data() == copy.data());
    check(copy == std::string(12, '\0') && zero->total == 23);
}
void snapshots() {
    Timeline t(identity, 4096, 0);
    auto zero = std::make_shared<Zeros>();
    t.append_blob(1, 1, {{1, 1, 128, zero_hash(128)}, zero}, 1);
    t.append_text(1, 128, "!", 2);
    std::vector<std::thread> threads;
    for (int i = 0; i < 8; ++i) threads.emplace_back([&] {
        for (int j = 0; j < 100; ++j) check(t.read_text(1, 127, 4) == std::string_view("\0!", 2));
    });
    for (auto& thread : threads) thread.join();
    check(zero->total == 1);
    t.append_text(1, 129, "?", 3);
    check(t.read_text(1, 127, 2) == std::string_view("\0!", 2) && zero->total == 2);
    check(t.read_text(1, 126, 4) == std::string_view("\0\0!?", 4) && zero->total == 4);
    auto prefix = blob::Reader::memory("prefix");
    t.revise_blob(1, prefix, 4);
    auto v = t.read_text(1, 2, 4);
    check(v.data() == prefix.try_view(2, 4)->text().data());
    std::string expected = "prefix";
    std::vector<blob::Reader> history;
    for (Number i = 0; i < 4096; ++i) {
        auto chunk = std::to_string(i);
        t.append_text(1, expected.size(), chunk, i + 5);
        expected += chunk;
        history.push_back(t.text_reader(1));
    }
    auto first = history.front().try_view(6, 1).value();
    check(first.text().data() == history.back().try_view(6, 1)->text().data());
    check(history[31].materialize() == expected.substr(0, history[31].size()));
    check(history.back().verify() && history.back().materialize() == expected);
    check(t.read_text(1, 0, expected.size() + 1) == expected);
    rejected([&] { t.read_text(1, expected.size() + 1, 0); });
}
void streaming() {
    constexpr Number n = (Number{16} << 20) + 7;
    auto zero = std::make_shared<Zeros>();
    Timeline t(identity);
    t.append(1, 1, "inline", 1);
    auto old = t.text_reader(1);
    t.revise_blob(1, {{1, 1, n, zero_hash(n)}, zero}, 2);
    auto ref = t.find(1)->reference.value();
    Sink sink;
    TextReader stream(ref, sink);
    auto first = t.read_chunk(ref, 0, 32768);
    auto second = t.read_chunk(ref, 32768, 32768);
    check(stream.append(*second) == Status::Gap && !sink.size());
    auto corrupt = *first;
    corrupt.back() ^= 1;
    check(stream.append(corrupt) == Status::Conflict && !sink.size());
    check(stream.append(*first) == Status::Applied && stream.append(*first) == Status::Duplicate);
    check(stream.append(*second) == Status::Applied && stream.append(*first) == Status::Stale);
    rejected([&] { TextReader other(ref, sink); });
    while (!stream.complete())
        check(stream.append(*t.read_chunk(ref, stream.offset(), 32768)) == Status::Applied);
    check(sink.size() == n && sink.hash == ref.hash && zero->total == n);
    check(sink.largest == 32768 && zero->largest == 32768 && old.materialize() == "inline");
    rejected([&] { stream.text(); });
}
void integrity() {
    Timeline t(identity);
    auto zero = std::make_shared<Zeros>();
    t.append_blob(1, 1, {{4, 2, 10, 7}, zero}, 1);
    auto bad = t.find(1)->reference.value();
    Sink sink;
    TextReader failed(bad, sink);
    check(failed.append(*t.read_chunk(bad, 0, 7)) == Status::Applied);
    check(failed.append(*t.read_chunk(bad, 7, 3)) == Status::Conflict && sink.size() == 7 && !failed.complete());
    t.revise_blob(1, blob::Reader::memory("abc"), 2);
    auto view = t.text_reader(1).try_view(0, 3).value();
    t.append_text(1, 3, "def", 3);
    auto ref = t.find(1)->reference.value();
    auto limited = blob::memory_writer(3);
    TextReader partial(ref, *limited);
    rejected([&] { partial.append(*t.read_chunk(ref, 0, 6)); });
    check(!partial.offset() && !limited->size());
    auto writer = blob::memory_writer(6);
    TextReader out(ref, *writer);
    check(out.append(*t.read_chunk(ref, 0, 6)) == Status::Applied && out.complete());
    check(writer->finish().materialize() == "abcdef");
    auto tail = t.text_reader(1).try_view(3, 3).value();
    t.append_text(1, 6, std::string(8192, 'z'), 4);
    t.revise_blob(1, {}, 5);
    check(tail.text() == "def");
    check(!t.find(1)->reference && t.read_text(1, 0, 1).empty() && view.text() == "abc");
}
}
int main() {
    sparse();
    snapshots();
    streaming();
    integrity();
}
