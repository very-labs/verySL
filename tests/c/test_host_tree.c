#include <vsl/vsl_edit.h>
#include <vsl/vsl_host.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)
#define TABLE(name, id) CHECK(!vsl_get_api(VSL_API_MAJOR, id, sizeof name, &name))
#define S(x) {x, sizeof(x) - 1}

int main(void) {
    vsl_document_api docs;
    vsl_host_api host;
    vsl_live_api live;
    TABLE(docs, VSL_MODULE_DOCUMENT);
    TABLE(host, VSL_MODULE_HOST);
    TABLE(live, VSL_MODULE_LIVE);
    vsl_context* ctx;
    const vsl_context_options options = {sizeof options, VSL_DOC_INDEX, 0, 0};
    CHECK(!docs.context_create(&options, &ctx));
    const vsl_string sources[] = {
        S("Config { Limit = 5\nRows = [{ Size = 3 }, [1, 2], \"a\"] }\n"),
        S("Extra = 8\nConfig { Limit = 5\nRows = [{ Size = 3 }, [1, 2], \"a\"] }\n"),
        S("Config { Limit = 5\nRows = [{ Size = 4 }, [1, 2], \"a\"] }\n"),
        S("Config { Limit = 5\nRows = [{ Count = 4 }, [1, 2], \"a\"] }\n"),
        S("Config { Limit = 5\nRows = [{ Count = 4 }, [2, 1], \"a\"] }\n"),
        S("Config { Limit = 5\nRows = [] }\n"),
        S("Config { Limit = 6\nRows = [] }\n"),
        S("Config { Limit = 6\nRows {} }\n"),
        S("Config { Limit = 6\nRows = [Missing] }\n")
    };
    vsl_document* d[9];
    for (size_t i = 0; i < 9; ++i) CHECK(!docs.parse(ctx, &sources[i], &d[i], NULL));
#ifndef TEST_OFFLINE
    vsl_base_api base;
    vsl_codec_api codec;
    TABLE(base, VSL_MODULE_BASE);
    TABLE(codec, VSL_MODULE_CODEC);
    for (size_t i = 1; i < 5; i += 2) {
        vsl_buffer* bytes;
        CHECK(!codec.encode(d[i], VSL_ENCODE_SORTED_INDEX, &bytes));
        docs.release(d[i]);
        CHECK(!docs.open_view(ctx, bytes, &d[i], NULL));
        base.buffer_release(bytes);
    }
#endif
    vsl_host_field fields[] = {{9, S("/Config"), VSL_HOST_OBJECT}, {2, S("/Config/Rows"), VSL_HOST_LIST},
                               {7, S("/Config/Limit"), VSL_VALUE_INT}};
    vsl_bound *first, *current;
    size_t failed, count;
    CHECK(host.bind(d[7], fields, 3, &first, &failed) == VSL_STATUS_TYPE && !first && failed == 1);
    CHECK(host.bind(d[8], fields, 3, &first, &failed) == VSL_STATUS_UNSUPPORTED && !first && failed == 0);
    CHECK(!host.bind(d[0], fields, 3, &first, &failed));
    vsl_channel* channel;
    vsl_subscription *reader, *slow;
    CHECK(!live.create(first, &channel) && !live.subscribe(channel, &reader) && !live.subscribe(channel, &slow));
    uint64_t gen, slot;
    CHECK(!live.poll(slow, &gen, &current));
    host.release(current);
    for (size_t i = 0; i <= 6; ++i) {
        if (i) CHECK(!live.update(channel, i, d[i], &gen, &failed) && gen == i + 1);
        CHECK(!live.poll(reader, &gen, &current) && gen == i + 1);
        CHECK(!host.changes(current, &count) && count == (!i ? 3u : i == 1 ? 0u : 2u));
        if (count) {
            CHECK(!host.changed_at(current, 0, &slot) && slot == 9);
            CHECK(!host.changed_at(current, 1, &slot) && slot == (i == 6 ? 7u : 2u));
        }
        host.release(current);
    }
    CHECK(live.update(channel, 7, d[7], &gen, &failed) == VSL_STATUS_TYPE && gen == 7 && failed == 1);
    CHECK(live.update(channel, 7, d[8], &gen, &failed) == VSL_STATUS_UNSUPPORTED && gen == 7 && failed == 0);
    CHECK(live.poll(reader, &gen, &current) == VSL_STATUS_NOT_FOUND && gen == 7 && !current);
    CHECK(!live.update(channel, 7, d[1], &gen, &failed));
    CHECK(!live.poll(slow, &gen, &current) && gen == 8 && !host.changes(current, &count) && !count);
    host.release(current);
    live.unsubscribe(reader);
    live.unsubscribe(slow);
    live.release(channel);
    for (size_t i = 0; i < 9; ++i) docs.release(d[i]);
    vsl_entry_info rows, size;
    vsl_document* retained;
    CHECK(!host.read(first, 2, &rows) && rows.body_kind == VSL_BODY_LIST && rows.child_count == 3);
    CHECK(!host.document(first, &retained));
    host.release(first);
    vsl_entry_id row, id;
    CHECK(!docs.child_at(retained, rows.id, 0, &row) && !docs.child_at(retained, row, 0, &id));
    CHECK(!docs.read(retained, id, &size) && size.int_value == 3);
    docs.release(retained);
    for (size_t depth = 63; depth <= 64; ++depth) {
        char text[180] = "Config { Rows = ";
        const size_t off = strlen(text);
        memset(text + off, '[', depth);
        text[off + depth] = '1';
        memset(text + off + depth + 1, ']', depth);
        strcpy(text + off + 2 * depth + 1, " }\n");
        const vsl_string input = {text, strlen(text)};
        CHECK(!docs.parse(ctx, &input, &retained, NULL));
        if (depth == 63) {
            CHECK(!host.bind(retained, fields, 1, &first, &failed));
            host.release(first);
        } else CHECK(host.bind(retained, fields, 1, &first, &failed) == VSL_STATUS_RANGE && !first && failed == 0);
        docs.release(retained);
    }
    docs.context_release(ctx);
    return 0;
}
