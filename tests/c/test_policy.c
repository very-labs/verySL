#include <vsl/vsl_policy.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)
#define TABLE(name, id) CHECK(!vsl_get_api(VSL_API_MAJOR, id, sizeof name, &name))
#define S(x) {x, sizeof(x) - 1}

int main(void) {
    vsl_document_api docs;
    vsl_schema_api schema;
    vsl_shape_api shape;
    vsl_policy_api policy;
    vsl_base_api base;
    vsl_codec_api codec;
    TABLE(docs, VSL_MODULE_DOCUMENT);
    TABLE(schema, VSL_MODULE_SCHEMA);
    TABLE(shape, VSL_MODULE_SHAPE);
    TABLE(policy, VSL_MODULE_POLICY);
    TABLE(base, VSL_MODULE_BASE);
    TABLE(codec, VSL_MODULE_CODEC);
    vsl_context* ctx;
    CHECK(!docs.context_create(NULL, &ctx));
    const vsl_string type = S("Settings"), source = S(
        "Settings { #[Optional] Note = \"sample\"\n#[Optional] Extra { Name = \"\" }\n"
        "#[Default] Limit = -7\n#[Default] Scale = 2.5\nRows = [{ #[Default] Tag = \"basic\"\nSize = 1 }] }\n");
    vsl_document* proto;
    CHECK(!docs.parse(ctx, &source, &proto, NULL));
    vsl_schema *spec, *plain;
    CHECK(!policy.compile(ctx, proto, &spec));
    CHECK(!shape.compile(ctx, proto, &plain));
    docs.release(proto);
    uint64_t a, b, c, d;
    CHECK(!schema.hashes(spec, &a, &b) && !schema.hashes(plain, &c, &d) && a != c);
    const vsl_string path[] = {S("Rows"), S("*"), S("Tag")};
    vsl_field_policy p;
    CHECK(!policy.field(spec, &type, path, 3, &p));
    CHECK(p.flags == (VSL_FIELD_DEFAULT | VSL_FIELD_OPTIONAL) && p.fallback.kind == VSL_VALUE_STRING);
    CHECK(p.fallback.string_value.size == 5 && !memcmp(p.fallback.string_value.data, "basic", 5));
    CHECK(policy.field(plain, &type, path, 3, &p) == VSL_STATUS_UNSUPPORTED && !p.flags);
    const vsl_string text = S("Other = 42\nConfig { Rows = [{ Size = 4 }, { Size = 8\nTag = \"set\" }] }\n");
    vsl_document *input, *mapped;
    CHECK(!docs.parse(ctx, &text, &input, NULL));
    vsl_buffer* bytes;
    CHECK(!codec.encode(input, 0, &bytes) && !docs.open_view(ctx, bytes, &mapped, NULL));
    base.buffer_release(bytes);
    for (int i = 0; i < 2; ++i) {
        vsl_document *doc = i ? mapped : input, *result, *again;
        vsl_entry_id root, id;
        CHECK(!docs.child_at(doc, 0, 1, &root));
        vsl_schema_report* report;
        size_t count;
        CHECK(!schema.check(spec, &type, doc, root, 0, &report));
        CHECK(!schema.count(report, &count) && !count);
        schema.report_release(report);
        CHECK(!policy.apply(ctx, spec, &type, doc, root, &result));
        CHECK(!schema.check(plain, &type, doc, root, 0, &report));
        CHECK(!schema.count(report, &count) && count == 5);
        schema.report_release(report);
        docs.release(doc);
        const vsl_string limit = S("/Config/Limit"), scale = S("/Config/Scale"), note = S("/Config/Note"),
                         first = S("/Config/Rows/#0/Tag"), second = S("/Config/Rows/#1/Tag"), other = S("/Other");
        vsl_entry_info info;
        CHECK(!docs.find(result, &limit, &id) && !docs.read(result, id, &info) && info.int_value == -7);
        CHECK(!docs.find(result, &scale, &id) && !docs.read(result, id, &info) && info.float_value == 2.5);
        CHECK(!docs.find(result, &first, &id) && !docs.read(result, id, &info) && info.string_value.size == 5);
        CHECK(!docs.find(result, &second, &id) && !docs.read(result, id, &info) && info.string_value.size == 3);
        CHECK(!docs.find(result, &other, &id) && !docs.read(result, id, &info) && info.int_value == 42);
        CHECK(docs.find(result, &note, &id) == VSL_STATUS_NOT_FOUND);
        CHECK(!docs.child_at(result, 0, 1, &root) && !policy.apply(ctx, spec, &type, result, root, &again));
        CHECK(!docs.child_at(again, 0, 1, &root) && !docs.read(again, root, &info) && info.child_count == 3);
        docs.release(again);
        docs.release(result);
    }
    const vsl_string bad[] = {S("Config { Rows = [{}] }\n"), S("Config { Rows = []\nNote = 42 }\n")};
    for (size_t i = 0; i < 2; ++i) {
        vsl_document* result;
        vsl_entry_id root;
        CHECK(!docs.parse(ctx, bad+i, &input, NULL) && !docs.child_at(input, 0, 0, &root));
        CHECK(policy.apply(ctx, spec, &type, input, root, &result) == VSL_STATUS_TYPE && !result);
        docs.release(input);
    }
    const vsl_string invalid[] = {S("Config { #[Default] Items = [0] }\n"), S("Config { #[Optional, Default] N = 1 }\n")};
    for (size_t i = 0; i < 2; ++i) {
        vsl_schema* invalid_spec;
        CHECK(!docs.parse(ctx, invalid+i, &proto, NULL));
        CHECK(policy.compile(ctx, proto, &invalid_spec) == VSL_STATUS_INVALID_DATA && !invalid_spec);
        docs.release(proto);
    }
    const vsl_string quoted = S("Settings { #[Default] `rate/limit` = 7 }\n"), empty = S("Empty {}\n");
    vsl_schema* q;
    vsl_entry_id root;
    vsl_document* result;
    CHECK(!docs.parse(ctx, &quoted, &proto, NULL) && !policy.compile(ctx, proto, &q));
    docs.release(proto);
    CHECK(!docs.parse(ctx, &empty, &input, NULL) && !docs.child_at(input, 0, 0, &root));
    CHECK(!policy.apply(ctx, q, &type, input, root, &result));
    vsl_bytes printed;
    CHECK(!codec.print(result, &bytes) && !base.buffer_view(bytes, &printed));
    const vsl_string again = {(const char*)printed.data, printed.size};
    CHECK(!docs.parse(ctx, &again, &proto, NULL));
    docs.release(proto);
    base.buffer_release(bytes);
    docs.release(result);
    const vsl_context_options options = {sizeof options, 0, 0, 1};
    vsl_context* small;
    CHECK(!docs.context_create(&options, &small));
    CHECK(policy.apply(small, q, &type, input, root, &result) == VSL_STATUS_RANGE && !result);
    docs.context_release(small);
    docs.release(input);
    schema.release(q);
    const vsl_string bounds = S("Settings { #[Range{ min = -4, max = 9007199254740992 }, Default] Limit = 1\n"
                                "#[Optional, Range{ max = 0.5 }] Scale = 0.0\n#[Length{ max = 2 }] Tag = \"\"\n"
                                "#[Length{ min = 1, max = 2 }] Rows = [{ #[Range{ min = 1 }] Size = 0 }] }\n");
    CHECK(!docs.parse(ctx, &bounds, &proto, NULL));
    CHECK(!policy.compile(ctx, proto, &q));
    docs.release(proto);
    const vsl_string scenarios[] = {
        S("Config { Limit = -4\nScale = 0.5\nTag = \"ab\"\nRows = [{ Size = 1 }] }\n"),
        S("Config { Limit = 9007199254740993\nScale = 1.0\nTag = \"abc\"\nRows = [] }\n"),
        S("Config { Tag = \"\"\nRows = [{ Size = 0 }] }\n")
    };
    for (int i = 0; i < 3; ++i) {
        vsl_schema_report* report;
        size_t count;
        CHECK(!docs.parse(ctx, scenarios+i, &input, NULL));
        CHECK(!codec.encode(input, 0, &bytes) && !docs.open_view(ctx, bytes, &mapped, NULL));
        base.buffer_release(bytes);
        CHECK(!docs.child_at(mapped, 0, 0, &root));
        CHECK(!schema.check(q, &type, mapped, root, VSL_SCHEMA_PARTIAL | VSL_SCHEMA_ALLOW_EXTRA, &report));
        CHECK(!schema.count(report, &count) && count == (i == 0 ? 0u : i == 1 ? 4u : 1u));
        for (size_t j = 0; j < count; ++j) {
            vsl_schema_issue issue;
            CHECK(!schema.at(report, j, &issue));
            CHECK(issue.code == (j < 2 ? VSL_SCHEMA_OUT_OF_RANGE : VSL_SCHEMA_LENGTH));
            if (i == 2) CHECK(issue.field.size == 12 && !memcmp(issue.field.data, "/Rows/0/Size", 12));
        }
        schema.report_release(report);
        docs.release(mapped);
        CHECK(!docs.child_at(input, 0, 0, &root));
        if (i) CHECK(policy.apply(ctx, q, &type, input, root, &result) == VSL_STATUS_TYPE && !result);
        else {
            CHECK(!policy.apply(ctx, q, &type, input, root, &result));
            docs.release(result);
        }
        docs.release(input);
    }
    schema.release(q);
    const vsl_string malformed[] = {
        S("Settings { #[Range{ min = 3, max = 2 }] A = 0 }\n"),
        S("Settings { #[Default, Range{ min = 2 }] A = 0 }\n"),
        S("Settings { #[Length{ max = -1 }] A = [1] }\n"),
        S("Settings { #[Range{ max = 1.0 }] A = 1 }\n"),
        S("Settings { #[Range{ max = 1 }] A = \"\" }\n"),
        S("Settings { #[Length{ other = 1 }] A = \"\" }\n")
    };
    for (size_t i = 0; i < sizeof malformed / sizeof *malformed; ++i) {
        CHECK(!docs.parse(ctx, malformed+i, &proto, NULL));
        CHECK(policy.compile(ctx, proto, &q) == VSL_STATUS_INVALID_DATA && !q);
        docs.release(proto);
    }
    schema.release(spec);
    schema.release(plain);
    docs.context_release(ctx);
    return 0;
}
