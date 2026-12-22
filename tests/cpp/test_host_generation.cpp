#include <vsl/vsl_host.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace {
void check(bool ok) {
    if (!ok) {
        std::fputs("host generation check failed\n", stderr);
        std::abort();
    }
}
}

int main() {
    vsl_document_api docs{};
    vsl_host_api host{};
    vsl_live_api live{};
    check(!vsl_get_api(VSL_API_MAJOR, VSL_MODULE_DOCUMENT, sizeof docs, &docs));
    check(!vsl_get_api(VSL_API_MAJOR, VSL_MODULE_HOST, sizeof host, &host));
    check(!vsl_get_api(VSL_API_MAJOR, VSL_MODULE_LIVE, sizeof live, &live));
    vsl_context* ctx{};
    check(!docs.context_create(nullptr, &ctx));
    const vsl_string texts[] = {{"X = 1\nY = 1\n", 12}, {"Y = 2\nX = 2\n", 12}};
    vsl_document* d[2]{};
    for (int i = 0; i < 2; ++i) check(!docs.parse(ctx, texts + i, d + i, nullptr));
    docs.context_release(ctx);
    const vsl_host_field fields[] = {{1, {"/X", 2}, VSL_VALUE_INT}, {2, {"/Y", 2}, VSL_VALUE_INT}};
    vsl_bound* first{};
    vsl_channel* channel{};
    vsl_subscription* sub{};
    check(!host.bind(d[0], fields, 2, &first, nullptr));
    check(!live.create(first, &channel) && !live.subscribe(channel, &sub));
    host.release(first);
    constexpr uint64_t limit = 2001;
    std::atomic<unsigned> wins{};
    auto writer = [&] {
        uint64_t expected = 1;
        while (expected < limit) {
            uint64_t observed{};
            auto s = live.update(channel, expected, d[expected % 2], &observed, nullptr);
            check(observed > expected);
            if (!s) {
                check(observed == expected + 1);
                ++wins;
            } else check(s == VSL_STATUS_CONFLICT);
            expected = observed;
        }
    };
    std::thread left(writer), right(writer);
    uint64_t last = 0;
    while (last < limit) {
        uint64_t generation{};
        vsl_bound* frame{};
        auto status = live.poll(sub, &generation, &frame);
        if (status == VSL_STATUS_NOT_FOUND) { std::this_thread::yield(); continue; }
        check(!status && generation > last);
        vsl_entry_info x{}, y{};
        check(!host.read(frame, 1, &x) && !host.read(frame, 2, &y));
        check(x.int_value == y.int_value && x.int_value == (generation % 2 ? 1 : 2));
        host.release(frame);
        last = generation;
    }
    left.join();
    right.join();
    check(wins == limit - 1);
    live.unsubscribe(sub);
    live.release(channel);
    for (auto* doc : d) docs.release(doc);
}
