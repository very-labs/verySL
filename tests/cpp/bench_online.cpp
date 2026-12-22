#include "vsl/storage/persistent.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/window/window.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#ifdef VSL_BENCH_HEAP
#include <atomic>
#include <new>

// Keep allocation tracing out of the timing build. Only ordinary C++ allocations are counted.
namespace {
struct alignas(std::max_align_t) Header { size_t bytes; };
std::atomic<size_t> live_bytes{};
}
void* operator new(size_t n) {
    if (n > SIZE_MAX - sizeof(Header)) throw std::bad_alloc();
    auto* p = static_cast<Header*>(std::malloc(sizeof(Header) + n));
    if (!p) throw std::bad_alloc();
    p->bytes = n;
    live_bytes.fetch_add(n, std::memory_order_relaxed);
    return p + 1;
}
void operator delete(void* ptr) noexcept {
    if (!ptr) return;
    auto* p = static_cast<Header*>(ptr) - 1;
    live_bytes.fetch_sub(p->bytes, std::memory_order_relaxed);
    std::free(p);
}
void* operator new[](size_t n) { return ::operator new(n); }
void operator delete[](void* ptr) noexcept { ::operator delete(ptr); }
void operator delete(void* ptr, size_t) noexcept { ::operator delete(ptr); }
void operator delete[](void* ptr, size_t) noexcept { ::operator delete(ptr); }
#endif

namespace {
using namespace vsl;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;
constexpr window::Identity identity{1, 1, 1, 1, 1};
constexpr u32 batch_size = 10000, tail = 256, iterations = 1024;
constexpr window::Limits limits{100, 1 << 20};

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

double us(Clock::time_point start) {
    return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
}

struct Samples {
    std::vector<double> values;
    Samples() { values.reserve(iterations); }
    void add(Clock::time_point start) { values.push_back(us(start)); }
    void report(std::string_view name, u32 n) {
        std::sort(values.begin(), values.end());
        auto percentile = [&](size_t p) { return values.at((p * values.size() - 1) / 100); };
        std::cout << "case=" << name << " n=" << n << " samples=" << values.size()
                  << " p50_us=" << percentile(50) << " p95_us=" << percentile(95)
                  << " p99_us=" << percentile(99);
    }
};

auto delta(const window::Timeline& t, window::Subscription& sub) {
    auto batch = t.resume(sub, 16384, 1);
    require(batch.status == window::Status::Applied && batch.packets.size() == 1 && !batch.has_more,
            "unexpected subscription batch");
    sub = batch.next;
    return batch.packets.front();
}

void timeline(u32 n) {
    window::Timeline t(identity);
    const std::string body(64, 'x');
    auto start = Clock::now();
    for (u32 i = 1; i <= n; ++i) t.append(i, i, body, i);
    const double build_ms = us(start) / 1000;
    require(t.size() == n, "timeline size");
    std::cout << "case=seed n=" << n << " ms=" << build_ms << " retained_B=" << t.retained_bytes() << '\n';

    Samples latest, end_to_end;
    for (u32 i = 0; i < iterations; ++i) {
        start = Clock::now();
        auto page = t.latest(50);
        latest.add(start);
        auto wire = encode(page);
        window::Window local(identity, limits);
        auto status = local.merge(window::decode(*wire));
        end_to_end.add(start);
        require(status == window::Status::Applied && local.size() == 50 && local.find(n - 49) &&
                local.find(n) && local.find(n)->text == body, "first screen mismatch");
    }
    auto page = t.latest(50);
    auto wire = encode(page);
#ifdef VSL_BENCH_HEAP
    auto base = live_bytes.load();
#endif
    window::Window local(identity, limits);
    require(local.merge(window::decode(*wire)) == window::Status::Applied, "snapshot merge");
#ifdef VSL_BENCH_HEAP
    auto allocated = live_bytes.load() - base;
    std::cout << "case=heap50 n=" << n << " heap_B=" << allocated << " object_B=" << sizeof(local) << '\n';
#endif
    latest.report("latest50", n);
    std::cout << " wire_B=" << wire->size() << " resident_B=" << local.resident_bytes() << '\n';
    end_to_end.report("latest50_roundtrip", n);
    std::cout << '\n';
    for (u32 k : {50, 100, 500}) {
        Samples before;
        auto cursor = page.before();
        u32 last = n - 50;
        for (u32 i = 0; i < iterations; ++i) {
            if (last < k) { cursor = page.before(); last = n - 50; }
            start = Clock::now();
            auto older = t.before(cursor, k);
            before.add(start);
            require(older.records.size() == k && older.records.front().id == last - k + 1 &&
                    older.records.back().id == last, "page boundary");
            cursor = older.before();
            last -= k;
        }
        before.report("before", n);
        std::cout << " count=" << k << '\n';
    }
    Samples append, delivery;
    auto sub = t.follow_tail(page);
    size_t bytes = 0;
    for (u32 i = 1; i <= iterations; ++i) {
        const u64 id = n + i;
        start = Clock::now();
        t.append(id, id, body, id);
        append.add(start);
        auto packet = delta(t, sub);
        auto status = local.merge(window::decode(*packet));
        delivery.add(start);
        bytes += packet->size();
        require(status == window::Status::Applied && local.find(id) && local.find(id)->text == body &&
                local.size() <= limits.records && local.resident_bytes() <= limits.bytes, "live append");
    }
    append.report("append", n);
    std::cout << " wire_B_per_op=" << double(bytes) / iterations << '\n';
    delivery.report("append_roundtrip", n);
    std::cout << " records=" << local.size() << " resident_B=" << local.resident_bytes() << '\n';
}

void text_ranges(u32 prefix) {
    window::Timeline t(identity);
    t.append(1, 1, std::string(prefix / 2, 'a'), 1);
    if (prefix) t.append_text(1, prefix / 2, std::string(prefix / 2, 'b'), 2);
    auto sub = t.follow_tail();
    const std::string suffix(64, 'c');
    Samples append, read;
    size_t bytes = 0;
    for (u32 i = 0; i < iterations; ++i) {
        const auto offset = prefix + 64 * i;
        auto start = Clock::now();
        t.append_text(1, offset, suffix, 3 + i);
        append.add(start);
        auto packet = delta(t, sub);
        bytes += packet->size();
        const auto page = window::decode(*packet);
        require(page.records.size() == 1, "text record count");
        const auto& row = page.records.front();
        if (row.reference) {
            require(page.kind == window::Kind::Revise && row.reference->bytes == offset + suffix.size() &&
                    row.reference->revision == page.revision && t.read_text(1, offset, suffix.size()) == suffix,
                    "text reference delta");
        } else {
            require(page.kind == window::Kind::AppendText && page.offset == offset && row.text == suffix, "text delta");
        }
    }
    const auto size = prefix + 64 * iterations;
    std::string expected(prefix / 2, 'a');
    expected.append(prefix / 2, 'b').append(64 * iterations, 'c');
    if (const auto& ref = t.find(1)->reference) {
        window::TextReader reader(*ref);
        while (!reader.complete()) {
            auto part = t.read_chunk(*ref, reader.offset(), 32768);
            require(reader.append(*part) == window::Status::Applied, "text chunk");
        }
        require(reader.text() == expected, "restored text");
    }
    for (u32 i = 0; i < iterations; ++i) {
        constexpr u32 group = 32;
        std::array<u32, group> offsets;
        std::array<std::string, group> parts;
        for (u32 j = 0; j < group; ++j) offsets[j] = ((i * group + j) * 2654435761u) % (size - 511);
        auto start = Clock::now();
        for (u32 j = 0; j < group; ++j) parts[j].assign(t.read_text(1, offsets[j], 512));
        read.values.push_back(us(start) / group);
        for (u32 j = 0; j < group; ++j) require(expected.compare(offsets[j], 512, parts[j]) == 0, "range contents");
    }
    append.report("text_append64", prefix);
    std::cout << " wire_B_per_op=" << double(bytes) / iterations << " max_us=" << append.values.back() << '\n';
    read.report("text_copy512", prefix);
    std::cout << " text_B=" << size << '\n';
}

using storage::PersistentPublisher;
using compose::SharedSchema;

void fill(PersistentPublisher& p, u32 n) {
    for (u32 start = 0; start < n; start += batch_size) {
        compose::Splice splice{"items", start, 0, {}};
        splice.insert.reserve(batch_size);
        for (u32 i = 1; i <= batch_size; ++i) splice.insert.push_back({start + i, "Item"});
        compose::ChangeSet changes;
        changes.emplace_back(std::move(splice));
        p.publish(std::move(changes), start + batch_size);
    }
}

void verify(const PersistentPublisher& p, u32 n, u32 updates, live::Ack expected) {
    require(p.head() == expected && p.head().revision == n / batch_size + updates &&
            p.watermark() == n + updates && p.view().hash() == expected.hash &&
            std::get<i64>(p.view().get(n, "value")) == updates, "recovered state mismatch");
}

void durable(u32 n, const std::string& path, SharedSchema schema, bool crash) {
    live::Ack expected;
    {
        PersistentPublisher p(storage::open_sqlite(path), schema, 1, 1);
        fill(p, n);
        expected = p.head();
    }
    {
        auto start = Clock::now();
        PersistentPublisher p(storage::open_sqlite(path), schema, 1, 1);
        const double replay_ms = us(start) / 1000;
        verify(p, n, 0, expected);
        auto logs = p.stats();
        require(logs.replayed_records == n / batch_size, "journal replay count");
        std::cout << "case=journal_only n=" << n << " ms=" << replay_ms << " log_B=" << logs.log_bytes
                  << " replayed=" << logs.replayed_records << '\n';
        start = Clock::now();
        p.checkpoint();
        const double checkpoint_ms = us(start) / 1000;
        auto cp = p.stats();
        p.compact();
        require(cp.checkpoint_chunks && p.stats().log_records == 0, "compaction");
        std::cout << "case=checkpoint n=" << n << " ms=" << checkpoint_ms << " checkpoint_B="
                  << cp.checkpoint_bytes << " chunks=" << cp.checkpoint_chunks << '\n';
    }
    {
        auto start = Clock::now();
        PersistentPublisher p(storage::open_sqlite(path), schema, 1, 1);
        const double restore_ms = us(start) / 1000;
        verify(p, n, 0, expected);
        require(!p.stats().replayed_records, "unexpected replay");
        std::cout << "case=checkpoint_only n=" << n << " ms=" << restore_ms << '\n';
        Samples writes;
        for (u32 i = 1; i <= tail; ++i) {
            start = Clock::now();
            p.publish({compose::SetField{n, "value", i64(i)}}, n + i);
            writes.add(start);
        }
        expected = p.head();
        writes.report("sqlite_update", n);
        std::cout << " log_B=" << p.stats().log_bytes << " hash=" << expected.hash << std::endl;
        if (crash) std::_Exit(73);
    }
    auto start = Clock::now();
    PersistentPublisher p(storage::open_sqlite(path), schema, 1, 1);
    const double restart_ms = us(start) / 1000;
    verify(p, n, tail, expected);
    require(p.stats().replayed_records == tail, "normal restart replay count");
    std::cout << "case=normal_restart n=" << n << " ms=" << restart_ms << " replayed=" << tail << '\n';
}

void run(u32 n, SharedSchema schema) {
    timeline(n);
    const auto dir = "bench-online-" + std::to_string(Clock::now().time_since_epoch().count());
    require(fs::create_directory(dir), "scratch directory collision");
    const auto path = dir + "/journal.db";
    durable(n, path, std::move(schema), false);
    for (const char* suffix : {"", "-wal", "-shm", "-journal"}) fs::remove(path + suffix);
    fs::remove(dir);
}
} // namespace

int main(int argc, char** argv) try {
    auto parsed = vsl::text::parse_text("Item : Row { value = 0 }");
    require(!parsed.diags.has_errors(), "schema");
    auto schema = std::make_shared<vsl::compose::Schema>(vsl::wire::FrozenModel(parsed.model).view());
    std::cout << std::fixed << std::setprecision(3);
    if (argc == 1) {
        for (auto size : {0, 65536, 1048576, 16777216}) text_ranges(size);
        for (auto n : {100000, 1000000, 2000000}) run(n, schema);
        return 0;
    }
    require(argc >= 3, "usage: bench_online [--rows N | --window N | --crash N NEW_DIR | --recover N DIR HASH]");
    auto count = std::stoull(argv[2]);
    require(count && count <= 10000000 && count % batch_size == 0, "use a multiple of 10000 up to 10M");
    auto n = static_cast<vsl::u32>(count);
    const std::string_view mode = argv[1];
    if (mode == "--rows" && argc == 3) run(n, schema);
    else if (mode == "--window" && argc == 3) timeline(n);
    else if (mode == "--crash" && argc == 4) {
        require(fs::create_directory(argv[3]), "crash directory must be new");
        durable(n, std::string(argv[3]) + "/journal.db", schema, true);
    } else if (mode == "--recover" && argc == 5) {
        auto path = std::string(argv[3]) + "/journal.db";
        require(fs::is_regular_file(path), "crash database missing");
        auto hash = std::stoull(argv[4]);
        auto start = Clock::now();
        PersistentPublisher p(vsl::storage::open_sqlite(path), schema, 1, 1);
        const double recovery_ms = us(start) / 1000;
        verify(p, n, tail, {1, 1, n / batch_size + tail, n + tail, hash});
        require(p.stats().replayed_records == tail, "crash replay count");
        std::cout << "case=crash_restart n=" << n << " ms=" << recovery_ms << " replayed=" << tail << '\n';
    } else throw std::runtime_error("invalid benchmark arguments");
    return 0;
} catch (const std::exception& e) {
    std::cerr << "bench_online: " << e.what() << '\n';
    return 1;
}
