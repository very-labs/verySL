#include "vsl/wire/layout.hpp"
#include "vsl/text/parser.hpp"
#include <filesystem>
#include <fstream>
#include <stdexcept>

using namespace vsl;
using namespace vsl::wire;

static void check(bool ok) {
    if (!ok) throw std::runtime_error("layout invariant failed");
}
template<class F> static void rejects(F f) {
    try { f(); } catch (const std::logic_error&) { return; }
    throw std::runtime_error("invalid input accepted");
}

int main() {
    std::string src;
    for (int i = 0; i < 13; ++i)
        src += "R_" + std::to_string(i) + " : Row { n = " + std::to_string(i-6) +
               "\n b = " + std::to_string(i%2) + "\n x = " + std::to_string(i) + ".5\n k = 42 }\n";
    auto parsed = text::parse_text(src);
    check(!parsed.diags.has_errors());
    const FieldSpec schema[] = {{"b", ColumnType::Bool}, {"n", ColumnType::Int},
                                {"x", ColumnType::Float}, {"k", ColumnType::Int}};
    struct Row { u8 b; i64 n; double x; i64 k; };
    auto frozen = FrozenModel(parsed.model).view();
    for (auto kind : {LayoutKind::Compact, LayoutKind::Native, LayoutKind::SoA, LayoutKind::AoSoA}) {
        auto table = ScalarTable::compile(frozen, 0, schema, kind);
        auto copy = table;
        auto plan = copy.plan();
        if (kind == LayoutKind::Compact) check(plan.stride() == 25);
        else if (kind == LayoutKind::Native) {
            check(plan.stride() == sizeof(Row) && plan.fields()[1].offset == offsetof(Row, n));
            check(plan.fields()[2].offset == offsetof(Row, x) && plan.fields()[3].offset == offsetof(Row, k));
        } else {
            check(plan.fields()[3].constant.has_value());
            check(reinterpret_cast<uintptr_t>(copy.bytes().data()) % 64 == 0);
        }
        for (u32 r = 0; r < 13; ++r) {
            check(std::get<bool>(copy.at(r, 0)) == bool(r%2));
            check(std::get<i64>(copy.at(r, 1)) == i64(r)-6);
            check(std::get<double>(copy.at(r, 2)) == r+0.5);
            check(std::get<i64>(copy.at(r, 3)) == 42);
        }
        rejects([&] { table.at(13, 0); });
        rejects([&] { table.at(0, 4); });
        rejects([&] { plan.read(table.bytes().subspan(1), 0, 0); });
        const auto file = "layout-test.bin";
        {
            std::ofstream out(file, std::ios::binary);
            out.write(reinterpret_cast<const char*>(table.bytes().data()), table.bytes().size());
        }
        auto mapped = MmapFile::open(file);
        check(std::get<double>(plan.read(mapped.bytes(), 12, 2)) == 12.5);
        mapped.close();
        std::filesystem::remove(file);
    }
    auto test = [](std::string_view source, std::span<const FieldSpec> fields) {
        auto p = text::parse_text(source);
        check(!p.diags.has_errors());
        return ScalarTable::compile(ModelView(p.model), 0, fields, LayoutKind::SoA);
    };
    const FieldSpec one[] = {{"b", ColumnType::Bool}};
    auto constant = test("R : Row { b = 1 }", one);
    check(constant.bytes().empty() && std::get<bool>(constant.at(0, 0)));
    rejects([&] { test("R : Row { b = 2 }", one); });
    rejects([&] { test("R : Row { b = 1.5 }", one); });
    rejects([&] { test("R : Row { b = 1\n n = 1 }", one); });
    check(text::parse_text("R : Row { b = 1\n b = 0 }").diags.has_errors());
    auto duplicate = text::parse_text("R : Row { b = 1\n n = 0 }");
    check(!duplicate.diags.has_errors());
    auto& model = duplicate.model;
    const auto fields = model.container_entries(model.body_container_of(model.root_entries.at(0)));
    check(fields.size() == 2);
    model.entries[fields[1]].head = model.entries[fields[0]].head;
    rejects([&] { ScalarTable::compile(ModelView(model), 0, std::span(schema).first(2), LayoutKind::SoA); });
    rejects([&] { test("R : Row { b = 1 }", schema); });
}
