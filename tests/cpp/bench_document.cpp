#include "vsl/model/hash.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/vsl_document.h"
#include "vsl/wire/model_view.hpp"
#include "vsl/wire/vslb.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iomanip>
#include <iostream>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {
struct Counts { size_t calls = 0, bytes = 0; };
thread_local Counts* active = nullptr;
struct Probe {
    explicit Probe(Counts& counts) { active = &counts; }
    ~Probe() { active = nullptr; }
};

void* allocate(size_t n) noexcept {
    if (active) {
        ++active->calls;
        active->bytes += n;
    }
    return std::malloc(n ? n : 1);
}
}

void* operator new(size_t n) {
    if (auto* p = allocate(n)) return p;
    throw std::bad_alloc();
}
void* operator new[](size_t n) { return ::operator new(n); }
void* operator new(size_t n, const std::nothrow_t&) noexcept { return allocate(n); }
void* operator new[](size_t n, const std::nothrow_t&) noexcept { return allocate(n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }

namespace {
using namespace vsl;
using Clock = std::chrono::steady_clock;
using Doc = std::unique_ptr<vsl_document, decltype(vsl_document_api::release)>;
vsl_document_api api{};
vsl_base_api base{};

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

int number(std::string_view input, int max) {
    int result = 0;
    auto end = input.data() + input.size();
    auto r = std::from_chars(input.data(), end, result);
    check(r.ec == std::errc{} && r.ptr == end && result > 0 && result <= max, "invalid argument");
    return result;
}

vsl_string slice(std::string_view s) { return {s.data(), s.size()}; }
std::string_view string_of(vsl_string s) { return {s.data ? s.data : "", s.size}; }
void VSL_CALL drop(void*) {}

Doc open(vsl_context* ctx, const vsl_bytes& bytes, bool copy) {
    vsl_document* doc{};
    if (copy) {
        vsl_buffer* buf{};
        check(!base.buffer_copy(&bytes, &buf), "buffer copy");
        auto status = api.open_view(ctx, buf, &doc, nullptr);
        base.buffer_release(buf);
        check(!status, "open_view");
    } else check(!api.open_external(ctx, &bytes, drop, nullptr, &doc, nullptr), "open_external");
    return Doc(doc, api.release);
}

double median(std::vector<double>& values) {
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

template<class Run, class Verify>
void measure(const char* scenario, const char* operation, int rows, int samples, size_t input,
             const std::vector<const char*>& modes, Run run, Verify verify) {
    const size_t count = modes.size();
    std::vector<std::vector<double>> times(count);
    std::vector<Counts> stats(count);
    for (size_t mode = 0; mode < count; ++mode) {
        verify(mode, run(mode));
        auto result = [&] {
            Probe probe(stats[mode]);
            return run(mode);
        }();
        verify(mode, result);
    }
    for (size_t round = 0; round < 5; ++round) {
        std::vector<std::vector<double>> series(count);
        for (int i = 0; i < samples; ++i) {
            for (size_t j = 0; j < count; ++j) {
                auto mode = (round + i + j) % count;
                auto start = Clock::now();
                auto result = run(mode);
                auto stop = Clock::now();
                verify(mode, result);
                series[mode].push_back(std::chrono::duration<double, std::micro>(stop - start).count());
            }
        }
        for (size_t i = 0; i < count; ++i) times[i].push_back(median(series[i]));
    }
    for (size_t i = 0; i < count; ++i) {
        bool read = std::string_view(operation) == "read";
        auto copy = std::string_view(modes[i]) == "copy_open" ? input : 0;
        std::cout << scenario << ',' << operation << ',' << modes[i] << ',' << rows << ',' << samples
                  << ',' << input << ',' << std::fixed << std::setprecision(3) << median(times[i])
                  << ',' << stats[i].calls << ',' << stats[i].bytes << ',' << copy
                  << ',' << (read ? rows * sizeof(vsl_entry_info) : 0) << '\n';
    }
}

void bench(vsl_context* ctx, int rows, int samples, bool strings) {
    std::string source = "package /bench\nRows = [\n";
    std::vector<std::string> expected;
    for (int i = 0; i < rows; ++i) {
        expected.push_back(strings ? std::string(192, 'a' + i % 26) + std::to_string(i) : std::to_string(i * 2));
        source += "Item { Id = " + std::to_string(i) + ", Value = ";
        if (strings) source += '"';
        source += expected.back();
        if (strings) source += '"';
        source += " }\n";
    }
    source += "]\n";
    auto parsed = text::parse_text(source);
    check(!parsed.diags.has_errors(), "fixture");
    const auto& model = parsed.model;
    const wire::ModelView arena(model);
    auto hashes = compute_hashes(model);
    wire::EncodeOptions options;
    options.include_index = true;
    options.index_kind = wire::IndexKind::Hash;
    auto bytes = wire::encode(model, options);
    auto view = wire::VslbView::open_verified(bytes);
    const vsl_bytes data{bytes.data(), bytes.size()};
    auto text = slice(source);
    vsl_document* raw{};
    check(!api.parse(ctx, &text, &raw, nullptr), "parse");
    Doc a(raw, api.release), b = open(ctx, data, false);
    std::vector<u32> arena_ids(rows), view_ids(rows), a_ids(rows), b_ids(rows);
    std::vector<vsl_entry_info> output(rows);
    for (int i = 0; i < rows; ++i) {
        auto path = "/bench/Rows/#" + std::to_string(i) + "/Value";
        auto key = slice(path);
        arena_ids[i] = arena.child_at(arena.child_at(arena.child_at(0, 0), i), 1);
        view_ids[i] = view.find_entry(path);
        check(arena_ids[i] && view_ids[i] && !api.find(a.get(), &key, &a_ids[i]) &&
              !api.find(b.get(), &key, &b_ids[i]), "fixture ID");
    }
    const char* scenario = strings ? "strings" : "ints";
    measure(scenario, "open", rows, samples, data.size, {"external", "copy_open"},
        [&](size_t mode) { return open(ctx, data, mode == 1); },
        [&](size_t, const Doc& doc) {
            vsl_document_info info{};
            check(!api.info(doc.get(), &info) && info.entry_count == view.entry_count(), "open result");
        });
    for (bool binary : {false, true}) {
        auto* doc = binary ? b.get() : a.get();
        const auto& ids = binary ? b_ids : a_ids;
        const auto& direct = binary ? view_ids : arena_ids;
        auto run = [&](size_t mode) -> size_t {
            if (mode == 2) {
                size_t n{};
                check(!api.read_many(doc, ids.data(), ids.size(), output.data(), output.size(), &n), "batch");
                return n;
            }
            if (mode == 1) {
                for (size_t i = 0; i < ids.size(); ++i) check(!api.read(doc, ids[i], &output[i]), "single");
                return ids.size();
            }
            for (size_t i = 0; i < direct.size(); ++i) {
                auto& row = output[i];
                row = {};
                const auto id = row.id = direct[i];
                ValueKind kind;
                u64 payload;
                if (binary) {
                    row.name = slice(view.entry_name(id));
                    row.type_name = slice(view.entry_type_name(id));
                    row.mount_count = view.entry_mount_count(id);
                    row.hash = view.entry_hash_at(id);
                    check(!view.tail_body_container(view.entry_tail(id)), "expected leaf");
                    auto vid = view.entry_value_id(id);
                    kind = static_cast<ValueKind>(view.value_kind(vid));
                    payload = view.value_payload(vid);
                } else {
                    row.name = slice(arena.name(id));
                    const auto& entry = model.entries[id];
                    row.mount_count = entry.mounts_cnt;
                    row.hash = hashes.entry_hashes[id];
                    check(!model.body_container_of(entry) && model.tails[entry.tail].kind != TailKind::Typed,
                          "expected untyped leaf");
                    const auto& val = model.values[model.value_of_entry(entry)];
                    kind = val.kind;
                    payload = val.payload;
                }
                if (kind == ValueKind::String) {
                    row.value_kind = VSL_VALUE_STRING;
                    row.string_value = slice(binary ? view.string_at(static_cast<u32>(payload)) : arena.str(static_cast<u32>(payload)));
                } else {
                    check(kind == ValueKind::Int, "expected integer");
                    row.value_kind = VSL_VALUE_INT;
                    row.int_value = std::bit_cast<int64_t>(payload);
                }
            }
            return direct.size();
        };
        auto verify = [&](size_t mode, size_t n) {
            check(n == output.size(), "row count");
            for (size_t i = 0; i < n; ++i) {
                const auto& row = output[i];
                check(!row.status && row.id == (mode ? ids : direct)[i] && !row.child_count && !row.body_kind &&
                      !row.mount_count && !row.type_name.size && string_of(row.name) == "Value" &&
                      row.hash == hashes.entry_hashes[arena_ids[i]], "entry");
                if (strings) {
                    check(row.value_kind == VSL_VALUE_STRING && string_of(row.string_value) == expected[i], "string");
                    if (binary) check(row.string_value.data == view.string_at(static_cast<u32>(
                        view.value_payload(view.entry_value_id(view_ids[i])))).data(), "not borrowed");
                } else check(row.value_kind == VSL_VALUE_INT && row.int_value == static_cast<int64_t>(2 * i), "int");
            }
        };
        measure(scenario, "read", rows, samples, binary ? data.size : source.size(),
                binary ? std::vector<const char*>{"view_cpp", "view_c", "view_many"}
                       : std::vector<const char*>{"arena_cpp", "arena_c", "arena_many"}, run, verify);
    }
}
}

int main(int argc, char** argv) try {
    check(argc <= 3, "usage: bench_document [rows] [odd samples]");
    int rows = argc > 1 ? number(argv[1], 100000) : 1024;
    int samples = argc > 2 ? number(argv[2], 1001) : 11;
    check(samples % 2 == 1, "samples must be odd");
    check(!vsl_get_api(VSL_API_MAJOR, VSL_MODULE_BASE, sizeof base, &base) &&
          !vsl_get_api(VSL_API_MAJOR, VSL_MODULE_DOCUMENT, sizeof api, &api), "ABI");
    vsl_context* raw{};
    check(!api.context_create(nullptr, &raw), "context");
    std::unique_ptr<vsl_context, decltype(api.context_release)> ctx(raw, api.context_release);
    std::cout << "scenario,operation,mode,rows,samples_per_round,input_bytes,median_us,allocations,allocated_bytes,payload_copy_bytes,output_bytes\n";
    for (bool strings : {false, true}) bench(ctx.get(), rows, samples, strings);
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
