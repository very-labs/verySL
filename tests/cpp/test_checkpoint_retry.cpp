#include "vsl/live/checkpoint.hpp"
#include "vsl/text/parser.hpp"
#include <cstdlib>
#include <new>

using namespace vsl;
using namespace vsl::live;
static thread_local int countdown = -1;

void* operator new(std::size_t n) {
    if (countdown >= 0 && countdown-- == 0) throw std::bad_alloc();
    if (auto p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

int main() {
    auto model = text::parse_text("Item : Row { text = \"\" }");
    compose::EditLayer base(wire::FrozenModel(model.model).view());
    compose::Splice seed{"q",0,0,{}};
    for (u64 i=1; i<=512; ++i) seed.insert.push_back({i,"Item"});
    base.apply({seed,compose::SetField{1,"text",std::string("before")}});
    auto original = base.snapshot();
    compose::ChangeSet edits{compose::Move{512,"other",0},compose::Splice{"q",128,0,{{513,"Item"}}},
                             compose::AppendText{1,"text",6,"!"}};
    auto attempt = base;
    for (int i=0; ; ++i) {
        countdown = i;
        try {
            attempt.apply(edits);
            countdown = -1;
            if (!i || attempt.read_text(1,"text",0,7)!="before!" || base.snapshot()!=original) return 3;
            break;
        } catch (const std::bad_alloc&) {
            countdown = -1;
            if (attempt.hash()!=base.hash() || attempt.snapshot()!=original || base.snapshot()!=original) return 4;
        }
    }
    Publisher pub(wire::FrozenModel(model.model).view(),1,1,0);
    pub.publish({compose::Splice{"items",0,0,{{1,"Item"},{2,"Item"}}},
                 compose::SetField{1,"text",std::string(1024,'a')},
                 compose::SetField{2,"text",std::string(100000,'b')}},1);
    auto writer = pub.begin_checkpoint();
    while (!writer.done()) {
        auto initial = writer;
        auto expected = writer.next(4096);
        for (int i = 0; ; ++i) {
            auto attempt = initial;
            countdown = i;
            try {
                auto packet = attempt.next(4096);
                countdown = -1;
                if (!i || packet != expected) return 1;
                break;
            } catch (const std::bad_alloc&) {
                countdown = -1;
                if (attempt.position() != initial.position() || attempt.next(4096) != expected ||
                    attempt.done() != writer.done()) return 2;
            }
        }
    }
}
