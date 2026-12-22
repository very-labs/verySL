#include <vsl/vsl_edit.h>
#include <vsl/vsl_schema.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)
#define TABLE(name, id) CHECK(!vsl_get_api(VSL_API_MAJOR, id, sizeof name, &name))
#define STR(x) {x, sizeof(x) - 1}

int main(void) {
    vsl_base_api base;
    vsl_document_api doc;
    vsl_codec_api codec;
    vsl_schema_api api;
    TABLE(base, VSL_MODULE_BASE);
    TABLE(doc, VSL_MODULE_DOCUMENT);
    TABLE(codec, VSL_MODULE_CODEC);
    TABLE(api, VSL_MODULE_SCHEMA);
    vsl_context* ctx;
    CHECK(!doc.context_create(NULL, &ctx));
    const vsl_string type = STR("Actor"), other = STR("Label"), key = STR("HP");
    const vsl_string templates[] = {
        STR("Actor { HP = 10\n Speed = 1.5\n Name = \"a\" }\nLabel { HP = \"ok\" }\n"),
        STR("Actor { HP = 20\n Speed = 1.5\n Name = \"b\" }\nLabel { HP = \"ok\" }\n"),
        STR("Actor = 1\n"), STR("Actor { HP = [1] }\n"), STR("Actor { HP = Missing }\n"),
        STR("Actor { Alias.HP = 4 }\n")
    };
    vsl_schema* schema = NULL;
    uint64_t layout[2], defaults[2];
    for (size_t i = 0; i < sizeof templates / sizeof *templates; ++i) {
        vsl_document* prototype;
        CHECK(!doc.parse(ctx, &templates[i], &prototype, NULL));
        if (i == 1) {
            vsl_buffer* encoded;
            CHECK(!codec.encode(prototype, 0, &encoded));
            doc.release(prototype);
            CHECK(!doc.open_view(ctx, encoded, &prototype, NULL));
            base.buffer_release(encoded);
        }
        vsl_schema* compiled;
        vsl_status s = api.compile(ctx, prototype, &compiled);
        doc.release(prototype);
        if (i >= 2) {
            CHECK(s == VSL_STATUS_INVALID_DATA && !compiled);
            continue;
        }
        CHECK(!s && !api.hashes(compiled, &layout[i], &defaults[i]));
        if (i) schema = compiled;
        else api.release(compiled);
    }
    CHECK(layout[0] == layout[1] && defaults[0] != defaults[1]);
    vsl_schema_field a, b;
    CHECK(!api.field(schema, &type, &key, &a) && a.value_kind == VSL_VALUE_INT);
    CHECK(!api.field(schema, &other, &key, &b) && b.value_kind == VSL_VALUE_STRING);
    CHECK(a.id == b.id && a.index == b.index);
    CHECK(api.field(schema, &type, &other, &b) == VSL_STATUS_NOT_FOUND);
    const vsl_string data = STR("Hero { HP = 42\nSpeed = 2.0\nName = \"ok\" }\nBad { HP = 4.0\n Extra = 1 }\n"
                                "List = []\nQualified { Alias.HP = 4 }\n");
    vsl_document *input, *mapped;
    CHECK(!doc.parse(ctx, &data, &input, NULL));
    vsl_buffer* encoded;
    CHECK(!codec.encode(input, 0, &encoded));
    CHECK(!doc.open_view(ctx, encoded, &mapped, NULL));
    base.buffer_release(encoded);
    doc.context_release(ctx);
    vsl_schema_report* saved = NULL;
    for (int i = 0; i < 2; ++i) {
        vsl_document* d = i ? mapped : input;
        vsl_entry_id good, bad, list;
        CHECK(!doc.child_at(d, 0, 0, &good) && !doc.child_at(d, 0, 1, &bad) && !doc.child_at(d, 0, 2, &list));
        vsl_schema_report* report;
        size_t count;
        CHECK(api.check(schema, &key, d, good, 0, &report) == VSL_STATUS_NOT_FOUND && !report);
        CHECK(api.check(schema, &type, d, good, 8, &report) == VSL_STATUS_UNSUPPORTED && !report);
        CHECK(!api.check(schema, &type, d, good, 0, &report));
        CHECK(!api.count(report, &count) && !count);
        api.report_release(report);
        CHECK(!api.check(schema, &type, d, list, 0, &report));
        vsl_schema_issue issue;
        CHECK(!api.at(report, 0, &issue) && issue.code == VSL_SCHEMA_EXPECT_OBJECT);
        api.report_release(report);
        vsl_entry_id qualified;
        CHECK(!doc.child_at(d, 0, 3, &qualified));
        CHECK(!api.check(schema, &type, d, qualified, VSL_SCHEMA_ALLOW_EXTRA, &report));
        CHECK(!api.count(report, &count) && count == 4);
        CHECK(!api.at(report, 0, &issue) && issue.code == VSL_SCHEMA_INVALID_NAME);
        api.report_release(report);
        CHECK(!api.check(schema, &type, d, bad, VSL_SCHEMA_PARTIAL | VSL_SCHEMA_ALLOW_EXTRA, &report));
        CHECK(!api.count(report, &count) && count == 1);
        CHECK(!api.at(report, 0, &issue) && issue.code == VSL_SCHEMA_WRONG_KIND);
        CHECK(issue.expected_kind == VSL_VALUE_INT && issue.actual_kind == VSL_VALUE_FLOAT);
        api.report_release(report);
        CHECK(!api.check(schema, &type, d, bad, 0, &report));
        CHECK(!api.count(report, &count) && count == 4);
        CHECK(!api.at(report, 1, &issue) && issue.code == VSL_SCHEMA_UNKNOWN_FIELD);
        CHECK(!api.at(report, 2, &issue) && issue.code == VSL_SCHEMA_MISSING_FIELD && issue.entry == bad);
        if (i) saved = report;
        else api.report_release(report);
        doc.release(d);
    }
    api.release(schema);
    vsl_schema_issue issue;
    CHECK(!api.at(saved, 3, &issue) && issue.field.size == 5 && !memcmp(issue.field.data, "Speed", 5));
    CHECK(api.at(saved, 4, &issue) == VSL_STATUS_RANGE);
    api.report_release(saved);
    return 0;
}
