#include "vsl/text/parser.hpp"
#include "vsl/wire/vslb.hpp"
#include "vsl/wire/model_view.hpp"
#include <fstream>
#include <filesystem>
#include <stdexcept>

using namespace vsl;

static void check(bool ok) {
    if (!ok) throw std::runtime_error("storage invariant failed");
}

int main() {
    Model m;
    const std::string key("a\0b", 3);
    const auto id = m.intern_string(key);
    for (int i = 0; i < 4000; ++i) {
        m.intern_string(std::to_string(i));
        m.add_span({0, u32(i * 4), 4, u32(i)});
    }
    const auto big = m.add_span({m.intern_file("extra.vsl"), UINT32_MAX, 65537, UINT32_MAX});
    auto before = m;
    m.trim_storage();
    const Model& packed = m;
    check(m.spans.storage_bytes() < m.spans.size()*sizeof(Span));
    for (size_t i = 0; i < m.spans.size(); ++i) {
        const auto a = packed.spans[i], b = before.spans[i];
        check(a.file == b.file && a.offset == b.offset && a.line == b.line && a.length == b.length);
    }
    auto copy = m;
    copy.spans[big].length = 1;
    check(packed.spans[big].length == 65537 && copy.spans[big].length == 1);
    check(copy.intern_string(key) == id && copy.str(id) == key && copy.intern_string("") == 0);
    const auto long_id = copy.intern_string(std::string(100000, 'x'));
    auto sub = copy.intern_string(copy.str(long_id).substr(5));
    check(copy.str(sub).size() == 99995 && m.str(long_id).empty());
    auto parsed = text::parse_text("A : int32 = 1\nB : int32 = 2\n");
    auto& doc = parsed.model;
    auto opts = wire::EncodeOptions{.include_spans=true, .include_source=true};
    const auto bytes = wire::encode(doc, opts);
    doc.trim_storage();
    check(!parsed.diags.has_errors() && bytes == wire::encode(doc, opts));
    auto& a = doc.types[doc.tails[doc.entries[1].tail].a];
    auto& b = doc.types[doc.tails[doc.entries[2].tail].a];
    doc.parts[doc.chld[doc.refs[a.a].parts_off]].name = doc.intern_string("int64");
    check(doc.format_ref(a.a) == "int64" && doc.format_ref(b.a) == "int32");

    auto tree = text::parse_text("Root : Row { Count : int32 = 42\n Label = \"item\" }\n");
    check(!tree.diags.has_errors());
    auto verify = [](const wire::ModelView& v) {
        const auto root = v.find_child(0, "Root");
        check(root && v.child_count() == 1 && v.child_count(root) == 2);
        check(!v.child_at(root, 2) && !v.child_at(0, 1) && !v.child_count(UINT32_MAX));
        check(!v.value(UINT32_MAX) && v.name(UINT32_MAX).empty());
        check(v.value(v.find_child(root, "Count")).value().payload == 42);
        auto label = v.value(v.child_at(root, 1)).value();
        check(label.kind == ValueKind::String && v.str(u32(label.payload)) == "item");
    };
    verify(wire::ModelView(tree.model));
    auto snapshot = wire::FrozenModel(tree.model).view();
    tree.model.values[tree.model.value_of_entry(2)].payload = 77;
    verify(snapshot);
    check(wire::ModelView(tree.model).value(2)->payload == 77);
    tree.model.values[tree.model.value_of_entry(2)].payload = 42;
    auto frozen = wire::FrozenModel(tree.model);
    const auto path = "storage-test.vslb";
    {
        std::ofstream file(path, std::ios::binary);
        file.write(reinterpret_cast<const char*>(frozen.bytes().data()), frozen.bytes().size());
    }
    {
        auto mapped = wire::MappedModel(path).view();
        verify(mapped);
    }
    std::ofstream(path, std::ios::binary) << "invalid";
    bool rejected = false;
    try { wire::MappedModel bad(path); } catch (const std::exception&) { rejected = true; }
    std::filesystem::remove(path);
    check(rejected);
}
