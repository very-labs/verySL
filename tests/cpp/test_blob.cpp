#include <vsl/blob/blob.hpp>
#include <vsl/blob/receiver.hpp>
#include <algorithm>
#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace vsl::blob;
namespace {
void check(bool ok) { if (!ok) throw std::runtime_error("blob invariant"); }
template<class F> void reject(F fn) {
    try { fn(); } catch (const std::exception&) { return; }
    throw std::runtime_error("expected error");
}
struct Counting : Source {
    mutable std::uint64_t loaded = 0;
    void read_at(std::uint64_t pos, std::span<std::uint8_t> out) const override {
        loaded += out.size();
        std::fill(out.begin(), out.end(), pos == 0 ? 'a' : 'b');
    }
};
}
int main() {
    Reader empty;
    check(empty.verify() && empty.materialize().empty() && empty.try_view(0,0)->size()==0);
    auto input = std::string("\0xyz",4);
    auto writer = memory_writer(4);
    writer->append(bytes(input));
    reject([&]{ writer->append(bytes("x")); });
    auto value = writer->finish();
    reject([&]{ writer->finish(); });
    reject([&]{ writer->append({}); });
    check(value.verify() && value.materialize() == input && writer->size() == 4);
    auto view = value.try_view(0,4)->slice(1,3);
    value = {};
    auto held = std::move(view);
    check(view.size() == 0 && held.text() == "xyz");
    reject([&]{ held.slice(2,2); });
    reject([&]{ empty.read(UINT64_MAX, 1); });
    reject([&]{ empty.chunks(0,0,0,[](ByteView){}); });
    auto source = std::make_shared<Counting>();
    const auto size = std::uint64_t{1} << 33;
    Reader lazy({1,1,size,1},source);
    auto composite = Reader::concat({lazy,Reader::memory("end")});
    check(!source->loaded && composite.read(size-1,4)=="bend" && source->loaded==1);
    check(!composite.try_view(size-1,4) && composite.try_view(size,3)->text()=="end");
    reject([&]{ composite.read(size+2,SIZE_MAX); });
    std::vector<ByteView> kept;
    auto parts = Reader::concat({{},Reader::memory("abc"),{},Reader::memory("defgh"),{}});
    check(parts.verify(3));
    parts.chunks(0,8,4,[&](ByteView v){ parts = {}; kept.push_back(std::move(v)); });
    check(kept.size()==2 && kept.front().text()=="abcd" && kept.back().text()=="efgh");
    auto tree = Reader::memory("a");
    auto leaf = Reader::memory("b");
    for (int i=0; i<50000; ++i) tree = Reader::concat({tree,leaf});
    check(tree.try_view(0,1)->text()=="a" && tree.read(49999,2)=="bb" && tree.verify());
    auto sides = Reader::concat({leaf,tree,tree,leaf});
    check(sides.verify() && sides.read(50001,3)=="bab");
    auto sink = memory_writer(4);
    Receiver rx({2,3,4,hash(bytes("abcd"))},*sink);
    auto send = [&](std::uint64_t off, Bytes data){ rx.append(off,data,hash(data)); };
    reject([&]{ rx.append(0,bytes("ab"),0); });
    reject([&]{ send(1,bytes("ab")); });
    send(0,bytes("ab"));
    reject([&]{ send(0,bytes("ab")); });
    reject([&]{ send(2,bytes("xx")); });
    reject([&]{ rx.finish(); });
    check(rx.offset()==2 && sink->size()==2);
    send(2,bytes("cd"));
    check(rx.complete() && rx.finish().materialize()=="abcd");
    reject([&]{ rx.finish(); });
}
