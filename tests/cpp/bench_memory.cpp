#include "vsl/text/parser.hpp"
#include "vsl/wire/vslb.hpp"
#include "vsl/wire/layout.hpp"

#include <cstdio>
#include <sstream>
#ifdef __APPLE__
#include <malloc/malloc.h>
#endif

static long long heap_bytes() {
#ifdef __APPLE__
    malloc_statistics_t stats{};
    malloc_zone_statistics(nullptr, &stats);
    return static_cast<long long>(stats.size_in_use);
#else
    return -1;
#endif
}

int main() {
    std::ostringstream input;
    input << "package /bench/large\n\n";
    for (int i = 0; i < 10000; ++i) {
        input << "Panel_" << i << " : Widget {\n";
        for (int j = 0; j < 9; ++j)
            input << "    F_" << j << " : int32 = " << i * 100 + j << "\n";
        input << "}\n";
    }
    const auto text = input.str();
    const auto before = heap_bytes();
    auto parsed = vsl::text::parse_text(text);
    const auto after = heap_bytes();
    const auto& m = parsed.model;
    if (parsed.diags.has_errors() || m.entries.size() != 100001) return 1;
    const auto bin = vsl::wire::encode(m, true);
    const auto encoded = heap_bytes();
    auto view = vsl::wire::VslbView::open(bin);
    const auto opened = heap_bytes();
    auto decoded = vsl::wire::decode(bin);
    const auto loaded = heap_bytes();
    if (before >= 0)
        std::printf("heap deltas: parse=%lld view=%lld decode=%lld\n", after-before, opened-encoded, loaded-opened);
    size_t total = 0;
    auto report = [&](const char* name, const auto& v) {
        const auto cap = v.capacity() * sizeof(v[0]);
        total += cap;
        std::printf("%-12s count=%zu used=%zu capacity=%zu\n", name, v.size(), v.size()*sizeof(v[0]), cap);
    };
    report("source", m.source);
    total += m.strings.storage_bytes() + m.string_index_bytes() + m.spans.storage_bytes();
    std::printf("strings=%zu index=%zu spans=%zu\n", m.strings.storage_bytes(), m.string_index_bytes(), m.spans.storage_bytes());
    report("files", m.files);
    report("parts", m.parts);
    report("refs", m.refs);
    report("types", m.types);
    report("values", m.values);
    report("tails", m.tails);
    report("mounts", m.mounts);
    report("containers", m.containers);
    report("entries", m.entries);
    report("chld", m.chld);
    report("roots", m.root_entries);
    report("usings", m.usings);
    std::printf("array_capacity=%zu encoded=%zu view=%zu\n", total, bin.size(), sizeof(view));
    std::vector<vsl::wire::FieldSpec> schema;
    for (int i = 0; i < 9; ++i) schema.push_back({"F_" + std::to_string(i), vsl::ColumnType::Int});
    using namespace vsl::wire;
    for (auto kind : {LayoutKind::Compact, LayoutKind::Native, LayoutKind::SoA, LayoutKind::AoSoA}) {
        auto table = ScalarTable::compile(ModelView(m), 0, schema, kind);
        std::printf("layout=%d rows=%u bytes=%zu\n", int(kind), table.plan().rows(), table.bytes().size());
        if (std::get<vsl::i64>(table.at(9999, 8)) != 999908) return 2;
    }
    return view.entry_count() != 100000 || !decoded.structural_equals(m);
}
