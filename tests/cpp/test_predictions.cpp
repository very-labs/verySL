#include "vsl/live/predictions.hpp"
#include "vsl/text/parser.hpp"
#include <stdexcept>

using namespace vsl;
using namespace vsl::compose;
using namespace vsl::live;
static void check(bool ok) { if (!ok) throw std::runtime_error("prediction invariant failed"); }

int main() {
    auto schema = text::parse_text("Task : Row { priority = 0 }");
    auto base = wire::FrozenModel(schema.model).view();
    Publisher pub(base,7,1,4096);
    Replica sub(base,7);
    Splice initial{"later",0,0,{{1,"Task"},{2,"Task"}}};
    pub.publish({initial,Move{1,"now",0}},1);
    check(sub.receive(pub.checkpoint()) == Delivery::Applied);
    Predictions local;
    local.predict(sub,100,{2,"priority",i64(4)});
    local.predict(sub,101,{2,"priority",i64(5)});
    check(std::get<i64>(local.get(sub,2,"priority")) == 5);
    check(std::get<i64>(sub.view().get(2,"priority")) == 0);
    local.resolve(101);
    check(std::get<i64>(local.get(sub,2,"priority")) == 4);
    sub.receive(pub.publish({Splice{"later",0,1,{}}},11));
    check(local.reconcile(sub) == std::vector<u64>{100});
    local.predict(sub,102,{1,"priority",i64(7)});
    Publisher restart(base,7,2,128);
    check(sub.receive(restart.publish({initial},1)) == Delivery::Resync);
    check(sub.receive(restart.checkpoint()) == Delivery::Applied);
    check(std::get<i64>(local.get(sub,1,"priority")) == 0);
    check(local.reconcile(sub) == std::vector<u64>{102});
    local.predict(sub,103,{1,"priority",i64(9)});
    check(sub.receive(restart.publish({SetField{1,"priority",i64(8)}},2)) == Delivery::Applied);
    check(local.reconcile(sub).empty() && sub.ack() == restart.head());
    check(std::get<i64>(local.get(sub,1,"priority")) == 9);
    local.resolve(103);
    check(std::get<i64>(local.get(sub,1,"priority")) == 8);
}
