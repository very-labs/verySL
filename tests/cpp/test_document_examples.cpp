#include "vsl/vsl_edit.h"
#include "vsl/text/parser.hpp"
#include "vsl/wire/vslb.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
thread_local size_t allocations;
thread_local bool fail_next;
void* allocate(size_t size) noexcept {
    ++allocations;
    if (fail_next) { fail_next = false; return nullptr; }
    return std::malloc(size ? size : 1);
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
vsl_document_api api{};
vsl_base_api mem{};
vsl_codec_api codec{};
size_t compared;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
bool equal(vsl_string a, vsl_string b) {
    return a.size == b.size && (!a.size || !std::memcmp(a.data, b.data, a.size));
}
void compare(vsl_document* a, uint32_t x, vsl_document* b, uint32_t y) {
    const auto before = allocations;
    vsl_entry_info left{}, right{};
    size_t count;
    check(!api.read(a, x, &left) && !api.read_many(b, &y, 1, &right, 1, &count) && !right.status, "read");
    check(equal(left.name, right.name) && equal(left.type_name, right.type_name), "leaf names");
    check(left.body_kind == right.body_kind && left.child_count == right.child_count &&
          left.mount_count == right.mount_count, "container");
    check(left.hash == right.hash, "entry hash");
    check(left.value_kind == right.value_kind && equal(left.string_value, right.string_value) &&
          left.int_value == right.int_value &&
          std::bit_cast<uint64_t>(left.float_value) == std::bit_cast<uint64_t>(right.float_value), "value");
    ++compared;
    for (uint32_t i = 0; i < left.child_count; ++i) {
        uint32_t l{}, r{};
        check(!api.child_at(a, x, i, &l) && !api.child_at(b, y, i, &r), "child");
        compare(a, l, b, r);
    }
    check(allocations == before, "ID query allocated");
}

void test(vsl_context* ctx, const std::string& source) {
    vsl_string bytes{source.data(), source.size()};
    vsl_document* raw{};
    check(!api.parse(ctx, &bytes, &raw, nullptr), "parse");
    std::unique_ptr<vsl_document, decltype(api.release)> arena(raw, api.release);
    auto parsed = vsl::text::parse_text(source);
    vsl_buffer* buf{};
    check(!codec.print(arena.get(), &buf), "print");
    std::unique_ptr<vsl_buffer, decltype(mem.buffer_release)> printed(buf, mem.buffer_release);
    vsl_bytes data{};
    check(!mem.buffer_view(buf, &data), "text bytes");
    vsl_string text{reinterpret_cast<const char*>(data.data), data.size};
    check(!api.parse(ctx, &text, &raw, nullptr), "reparse");
    std::unique_ptr<vsl_document, decltype(api.release)> round(raw, api.release);
    for (auto kind : {vsl::wire::IndexKind::Sorted, vsl::wire::IndexKind::Hash}) {
        vsl::wire::EncodeOptions opts;
        opts.include_index = true;
        opts.index_kind = kind;
        auto binary = vsl::wire::encode(parsed.model, opts);
        vsl_bytes input{binary.data(), binary.size()};
        check(!codec.decode(ctx, &input, &raw), "decode");
        std::unique_ptr<vsl_document, decltype(api.release)> decoded(raw, api.release);
        for (auto* doc : {arena.get(), round.get(), decoded.get()}) {
            auto flags = VSL_ENCODE_HASHES | (kind == vsl::wire::IndexKind::Hash ?
                                             VSL_ENCODE_HASH_INDEX : VSL_ENCODE_SORTED_INDEX);
            check(!codec.encode(doc, flags, &buf), "encode");
            std::unique_ptr<vsl_buffer, decltype(mem.buffer_release)> encoded(buf, mem.buffer_release);
            check(!mem.buffer_view(buf, &data) && data.size == input.size &&
                  !std::memcmp(data.data, input.data, data.size), "codec bytes");
        }
        auto drop = +[](void*) {};
        check(!api.open_external(ctx, &input, drop, nullptr, &raw, nullptr), "verify");
        std::unique_ptr<vsl_document, decltype(api.release)> view(raw, api.release);
        vsl_document_info a{}, b{};
        check(!api.info(arena.get(), &a) && !api.info(view.get(), &b), "info");
        check(a.root_count == b.root_count && a.metadata_count == b.metadata_count, "counts");
        uint32_t x{}, y{};
        const auto& m = parsed.model;
        std::vector<std::string> paths(m.entries.size());
        if (m.package_ref) paths[0] = m.format_ref(m.package_ref);
        for (const auto& item : m.scope_entries()) {
            auto& path = paths[item.entry_id];
            path = paths[item.parent_id] + "/" + m.scope_name(item);
            vsl_string key{path.data(), path.size()};
            const auto before = allocations;
            check(!api.find(arena.get(), &key, &x) && !api.find(view.get(), &key, &y), "address");
            vsl_entry_info left{}, right{};
            check(!api.read(arena.get(), x, &left) && !api.read(view.get(), y, &right) && left.hash == right.hash,
                  "address result");
            check(allocations == before, "address query allocated");
        }
        for (uint32_t i = 0; i < a.metadata_count; ++i) {
            check(!api.metadata_at(arena.get(), i, &x) && !api.metadata_at(view.get(), i, &y), "metadata");
            compare(arena.get(), x, view.get(), y);
        }
        for (uint32_t i = 0; i < a.root_count; ++i) {
            check(!api.child_at(arena.get(), 0, i, &x) && !api.child_at(view.get(), 0, i, &y), "root");
            compare(arena.get(), x, view.get(), y);
        }
    }
}
}

int main(int argc, char** argv) try {
    check(argc == 2 && !vsl_get_api(2, VSL_MODULE_DOCUMENT, sizeof api, &api), "document ABI");
    check(!vsl_get_api(2, VSL_MODULE_BASE, sizeof mem, &mem), "base ABI");
    check(!vsl_get_api(2, VSL_MODULE_CODEC, sizeof codec, &codec), "codec ABI");
    vsl_context* raw{};
    fail_next = true;
    check(api.context_create(nullptr, &raw) == VSL_STATUS_NO_MEMORY && !raw, "context OOM");
    check(!api.context_create(nullptr, &raw), "create");
    std::unique_ptr<vsl_context, decltype(api.context_release)> ctx(raw, api.context_release);
    vsl_string small{"X = 1", 5};
    vsl_document* doc{};
    fail_next = true;
    check(api.parse(raw, &small, &doc, nullptr) == VSL_STATUS_NO_MEMORY && !doc, "parse OOM");
    {
        auto parsed = vsl::text::parse_text("X = 1\n");
        auto& m = parsed.model;
        auto& value = m.values.at(m.value_of_entry(m.root_entries.at(0)));
        value.kind = vsl::ValueKind::Null;
        value.payload = 0;
        auto binary = vsl::wire::encode(m, true);
        vsl_bytes input{binary.data(), binary.size()};
        check(!api.open_external(raw, &input, +[](void*) {}, nullptr, &doc, nullptr), "null view");
        std::unique_ptr<vsl_document, decltype(api.release)> view(doc, api.release);
        uint32_t id{};
        vsl_entry_info row{};
        check(!api.child_at(doc, 0, 0, &id) && !api.read(doc, id, &row) &&
              row.value_kind == VSL_VALUE_NULL, "wire null");
    }
    size_t examples = 0;
    for (const auto& f : std::filesystem::recursive_directory_iterator(argv[1])) {
        if (f.path().extension() != ".vsl") continue;
        std::ifstream input(f.path(), std::ios::binary);
        check(input.good(), "example read");
        try { test(raw, std::string(std::istreambuf_iterator<char>(input), {})); }
        catch (...) { std::cerr << f.path() << ": "; throw; }
        ++examples;
    }
    check(examples && compared, "no examples");
    std::cout << examples << " examples; " << compared << " entry comparisons; no ID allocations\n";
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
