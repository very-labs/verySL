#include <vsl/vsl_compose.h>
#include <vsl/vsl_edit.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)
#define TABLE(name, id) CHECK(!vsl_get_api(VSL_API_MAJOR, id, sizeof name, &name))
#define STR(x) {x, sizeof(x) - 1}

static vsl_base_api base;
static vsl_document_api docs;
static vsl_codec_api codec;
static vsl_schema_api schema;
static vsl_shape_api shape;
static vsl_compose_api compose;
static vsl_context* ctx;
static const vsl_string type = STR("Actor");

static int load(const char* text, int mapped, vsl_document** out) {
    const vsl_string input = {text, strlen(text)};
    CHECK(!docs.parse(ctx, &input, out, NULL));
    if (mapped) {
        vsl_buffer* bytes;
        CHECK(!codec.encode(*out, 0, &bytes));
        docs.release(*out);
        CHECK(!docs.open_view(ctx, bytes, out, NULL));
        base.buffer_release(bytes);
        vsl_document_info info;
        CHECK(!docs.info(*out, &info) && (info.flags & VSL_DOC_VIEW) && !(info.flags & VSL_DOC_INDEX));
    }
    return 0;
}

static int prototypes(vsl_schema** out) {
    const char* samples[] = {
        "Actor { Stats { Speed = 1.5 }\nItems = [{ HP = 2 }]\nTags = [\"one\"] }\n",
        "Actor { Stats { Speed = 1.5 }\nItems = [{ HP = 7 }]\nTags = [\"one\"] }\n",
        "Actor { Stats { Speed = 1.5 }\nItems = [{ HP = 7.0 }]\nTags = [\"one\"] }\n",
        "Actor { Items = [] }\n", "Actor { Items = [1, 2] }\n", "Actor { Items = [1] }\n"
    };
    uint64_t layout[3], defaults[3];
    for (size_t i = 0; i < sizeof samples / sizeof *samples; ++i) {
        vsl_document* d;
        CHECK(!load(samples[i], i % 2, &d));
        vsl_schema* compiled;
        if (i == 5) {
            CHECK(schema.compile(ctx, d, &compiled) == VSL_STATUS_INVALID_DATA && !compiled);
        } else if (i >= 3) {
            CHECK(shape.compile(ctx, d, &compiled) == VSL_STATUS_INVALID_DATA && !compiled);
        } else {
            CHECK(!shape.compile(ctx, d, &compiled));
            CHECK(!schema.hashes(compiled, &layout[i], &defaults[i]));
            if (i == 1) *out = compiled;
            else schema.release(compiled);
        }
        docs.release(d);
    }
    CHECK(layout[0] == layout[1] && defaults[0] != defaults[1] && layout[1] != layout[2]);
    const vsl_string path[] = {STR("Items"), STR("*"), STR("HP")};
    const vsl_string speed[] = {STR("Stats"), STR("Speed")};
    vsl_schema_field f;
    CHECK(!schema.field(*out, &type, path, &f) && f.value_kind == VSL_VALUE_CONTAINER);
    CHECK(schema.field(*out, &type, path + 2, &f) == VSL_STATUS_NOT_FOUND);
    vsl_shape_info info;
    CHECK(!shape.describe(*out, &type, NULL, 0, &info));
    CHECK(info.body_kind == VSL_BODY_OBJECT && info.field_count == 3);
    CHECK(!shape.describe(*out, &type, path, 1, &info));
    CHECK(info.value_kind == VSL_VALUE_CONTAINER && info.body_kind == VSL_BODY_LIST && !info.field_count);
    CHECK(!shape.describe(*out, &type, path, 2, &info));
    CHECK(info.body_kind == VSL_BODY_OBJECT && info.field_count == 1);
    CHECK(!shape.describe(*out, &type, path, 3, &info));
    CHECK(info.value_kind == VSL_VALUE_INT && info.body_kind == VSL_BODY_NONE && !info.field_count);
    CHECK(!shape.describe(*out, &type, speed, 2, &info) && info.value_kind == VSL_VALUE_FLOAT);
    return 0;
}

static int issue_is(const vsl_schema_report* report, uint32_t code, const char* path) {
    size_t count;
    CHECK(!schema.count(report, &count) && count == (code ? 1u : 0u));
    if (code) {
        vsl_schema_issue issue;
        CHECK(!schema.at(report, 0, &issue) && issue.code == code);
        if (path) CHECK(issue.field.size == strlen(path) && !memcmp(issue.field.data, path, issue.field.size));
    }
    return 0;
}

static int instances(const vsl_schema* spec, int mapped) {
    const uint32_t both = VSL_SCHEMA_PARTIAL | VSL_SCHEMA_ALLOW_EXTRA;
    const struct { const char* text; uint32_t flags, code; const char* path; } cases[] = {
        {"Hero { Stats { Speed = 3.0 }\nItems = []\nTags = [] }\n", 0, 0, NULL},
        {"Hero { Stats { Speed = 3.0 }\nItems = [{ HP = 1 }, { HP = 2 }]\nTags = [\"a\", \"b\"] }\n", 0, 0, NULL},
        {"Hero { Items = [{ HP = 1 }, { HP = 2.5 }] }\n", both, VSL_SCHEMA_WRONG_KIND, "/Items/1/HP"},
        {"Hero { Tags = [\"a\", 7] }\n", both, VSL_SCHEMA_WRONG_KIND, "/Tags/1"},
        {"Hero { Items = [1] }\n", both, VSL_SCHEMA_EXPECT_OBJECT, "/Items/0"},
        {"Hero { Items { HP = 1 } }\n", both, VSL_SCHEMA_EXPECT_LIST, "/Items"},
        {"Hero { Stats = 1 }\n", both, VSL_SCHEMA_EXPECT_OBJECT, "/Stats"},
        {"Hero { Items = [{ Alias.HP = 1 }] }\n", both, VSL_SCHEMA_INVALID_NAME, NULL},
        {"Hero { Items = [{ Extra = 1 }] }\n", both, 0, NULL},
        {"Hero { Items = [{ Extra = 1 }] }\n", VSL_SCHEMA_PARTIAL, VSL_SCHEMA_UNKNOWN_FIELD, "/Items/0/Extra"},
        {"Hero { Stats { `x/y~z` = 1 } }\n", VSL_SCHEMA_PARTIAL, VSL_SCHEMA_UNKNOWN_FIELD, "/Stats/x~1y~0z"},
        {"Hero { Stats { Speed = 1.5 }\nItems = [{ Extra = 1 }]\nTags = [] }\n", VSL_SCHEMA_ALLOW_EXTRA,
         VSL_SCHEMA_MISSING_FIELD, "/Items/0/HP"}
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        vsl_document* d;
        CHECK(!load(cases[i].text, mapped, &d));
        vsl_entry_id root;
        CHECK(!docs.child_at(d, 0, 0, &root));
        vsl_schema_report* report;
        CHECK(!schema.check(spec, &type, d, root, cases[i].flags, &report));
        docs.release(d);
        CHECK(!issue_is(report, cases[i].code, cases[i].path));
        schema.report_release(report);
    }
    return 0;
}

static int nested_lists(void) {
    vsl_document *p, *d;
    vsl_schema* spec;
    CHECK(!load("Actor { Grid = [[1]] }\n", 0, &p));
    CHECK(!shape.compile(ctx, p, &spec));
    docs.release(p);
    CHECK(!load("Hero { Grid = [[], [1, 2.5]] }\n", 1, &d));
    vsl_entry_id root;
    vsl_schema_report* report;
    CHECK(!docs.child_at(d, 0, 0, &root));
    CHECK(!schema.check(spec, &type, d, root, 0, &report));
    CHECK(!issue_is(report, VSL_SCHEMA_WRONG_KIND, "/Grid/1/1"));
    schema.report_release(report);
    schema.release(spec);
    const vsl_context_options limits = {sizeof limits, 0, 0, 1};
    vsl_context* small;
    CHECK(!docs.context_create(&limits, &small));
    CHECK(!load("Actor { Grid = [[1]] }\n", 0, &p));
    CHECK(!shape.compile(small, p, &spec));
    docs.release(p);
    docs.context_release(small);
    CHECK(schema.check(spec, &type, d, root, 0, &report) == VSL_STATUS_RANGE && !report);
    docs.release(d);
    schema.release(spec);
    for (size_t depth = 63; depth <= 64; ++depth) {
        char text[180] = "Actor { Grid = ";
        size_t off = strlen(text);
        memset(text + off, '[', depth);
        text[off + depth] = '1';
        memset(text + off + depth + 1, ']', depth);
        strcpy(text + off + depth * 2 + 1, " }\n");
        CHECK(!load(text, 0, &p));
        if (depth == 63) {
            CHECK(!shape.compile(ctx, p, &spec));
            schema.release(spec);
        } else CHECK(shape.compile(ctx, p, &spec) == VSL_STATUS_RANGE && !spec);
        docs.release(p);
    }
    return 0;
}

int main(void) {
    TABLE(base, VSL_MODULE_BASE);
    TABLE(docs, VSL_MODULE_DOCUMENT);
    TABLE(codec, VSL_MODULE_CODEC);
    TABLE(schema, VSL_MODULE_SCHEMA);
    TABLE(shape, VSL_MODULE_SHAPE);
    TABLE(compose, VSL_MODULE_COMPOSE);
    CHECK(!docs.context_create(NULL, &ctx));
    vsl_schema* spec = NULL;
    CHECK(!prototypes(&spec));
    CHECK(!instances(spec, 0) && !instances(spec, 1));
    CHECK(!nested_lists());
    vsl_document *low, *high, *out;
    CHECK(!load("Hero { Stats { Speed = 1.5 }\nItems = []\nTags = [] }\n", 0, &low));
    CHECK(!load("Hero { Items = [{ HP = 9 }, { HP = \"bad\" }] }\n", 1, &high));
    const vsl_document* layers[] = {low, high};
    vsl_compose_rule rule = {STR("Hero"), spec, type, 0};
    vsl_compose_options opts = {sizeof opts, 0, NULL, 0, &rule, 1};
    vsl_compose_diagnostic diag;
    CHECK(compose.run(ctx, layers, 2, &opts, &out, &diag) == VSL_STATUS_TYPE && !out);
    CHECK(diag.rule_index == 0 && diag.report);
    docs.release(low);
    docs.release(high);
    schema.release(spec);
    docs.context_release(ctx);
    CHECK(!issue_is(diag.report, VSL_SCHEMA_WRONG_KIND, "/Items/1/HP"));
    schema.report_release(diag.report);
    return 0;
}
