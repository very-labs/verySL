#include <vsl/vsl_compose.h>
#include <vsl/vsl_edit.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)
#define TABLE(name, id) CHECK(!vsl_get_api(VSL_API_MAJOR, id, sizeof name, &name))
#define STR(x) {x, sizeof(x) - 1}

static vsl_document_api doc;
static vsl_compose_api compose;
static vsl_schema_api schema;
static vsl_codec_api codec;
static vsl_base_api base;
static vsl_context* ctx;

static int matches(const vsl_document* actual, const char* expected) {
    vsl_string text = {expected, strlen(expected)};
    vsl_document* parsed;
    CHECK(!doc.parse(ctx, &text, &parsed, NULL));
    vsl_buffer *a, *b;
    vsl_bytes x, y;
    CHECK(!codec.print(actual, &a) && !codec.print(parsed, &b));
    CHECK(!base.buffer_view(a, &x) && !base.buffer_view(b, &y));
    CHECK(x.size == y.size && !memcmp(x.data, y.data, x.size));
    base.buffer_release(a);
    base.buffer_release(b);
    doc.release(parsed);
    return 0;
}

static int layers(void) {
    const vsl_string weak = STR("A { X = 1\nY = 2\nZ = 3 }\nList = [1, 2]\nB { Old = 5 }\nGone = 3\n");
    const vsl_string strong = STR("A { Y = 8\n#[Inactive] X\nNew = 4 }\nList = [9]\n"
                                  "#[Reset] B { Fresh = 7 }\n#[Inactive] Gone\nC = 11\n");
    const char* expected = "A { Y = 8\nZ = 3\nNew = 4 }\nList = [9]\nB { Fresh = 7 }\nC = 11\n";
    vsl_document *first, *second, *view, *result, *delta, *replayed;
    CHECK(!doc.parse(ctx, &weak, &first, NULL) && !doc.parse(ctx, &strong, &second, NULL));
    vsl_buffer* bytes;
    CHECK(!codec.encode(second, 0, &bytes));
    CHECK(!doc.open_view(ctx, bytes, &view, NULL));
    base.buffer_release(bytes);
    doc.release(second);
    const vsl_document* inputs[] = {first, view};
    vsl_compose_diagnostic diag;
    CHECK(!compose.run(ctx, inputs, 2, NULL, &result, &diag));
    CHECK(diag.layer_index == SIZE_MAX && diag.rule_index == SIZE_MAX && !diag.report);
    CHECK(!matches(result, expected));
    CHECK(!matches(first, weak.data));
    vsl_compose_options keep = {sizeof keep, VSL_COMPOSE_KEEP_INACTIVE, NULL, 0, NULL, 0};
    CHECK(!compose.run(ctx, inputs, 2, &keep, &replayed, NULL));
    CHECK(!matches(replayed, "A { #[Inactive] X\nY = 8\nZ = 3\nNew = 4 }\nList = [9]\n"
                             "B { Fresh = 7 }\n#[Inactive] Gone\nC = 11\n"));
    doc.release(replayed);
    doc.release(view);
    CHECK(!compose.sparse(ctx, first, result, &delta));
    inputs[1] = delta;
    CHECK(!compose.run(ctx, inputs, 2, NULL, &replayed, NULL));
    doc.release(delta);
    doc.release(result);
    CHECK(!matches(replayed, expected));
    doc.release(replayed);
    const vsl_string target = STR("Gone = 1\nA = 3\n");
    CHECK(!doc.parse(ctx, &target, &second, NULL));
    CHECK(!compose.sparse(ctx, first, second, &delta));
    inputs[1] = delta;
    CHECK(!compose.run(ctx, inputs, 2, NULL, &replayed, NULL));
    CHECK(!matches(replayed, target.data));
    doc.release(replayed);
    doc.release(second);
    doc.release(delta);
    inputs[1] = NULL;
    CHECK(compose.run(ctx, inputs, 2, NULL, &result, &diag) == VSL_STATUS_ARGUMENT && !result && diag.layer_index == 1);
    const vsl_string unresolved = STR("#[!Absent] Actor = 1\n");
    CHECK(!doc.parse(ctx, &unresolved, &second, NULL));
    inputs[1] = second;
    CHECK(compose.run(ctx, inputs, 2, NULL, &result, &diag) == VSL_STATUS_INVALID_DATA && !result && diag.layer_index == 1);
    doc.release(second);
    CHECK(!compose.sparse(ctx, first, first, &delta));
    vsl_document_info info;
    CHECK(!doc.info(delta, &info) && !info.root_count);
    doc.release(delta);
    doc.release(first);
    return 0;
}

static int rules(void) {
    const vsl_string prototype = STR("Actor { HP = 1\nSpeed = 1.5 }\n");
    const vsl_string low = STR("Hero { HP = 9\nSpeed = 2.5 }\n");
    const vsl_string high = STR("#[Variant{ set = \"mode\", value = \"custom\" }] Hero { HP = \"bad\" }\n");
    vsl_document *p, *a, *b, *out;
    vsl_schema* spec;
    CHECK(!doc.parse(ctx, &prototype, &p, NULL) && !schema.compile(ctx, p, &spec));
    doc.release(p);
    CHECK(!doc.parse(ctx, &low, &a, NULL) && !doc.parse(ctx, &high, &b, NULL));
    const vsl_document* inputs[] = {a, b};
    vsl_compose_rule rule = {STR("Hero"), spec, STR("Actor"), 0};
    vsl_variant_selection choices[] = {{STR("mode"), STR("custom")}, {STR("mode"), STR("other")}};
    vsl_compose_options options = {sizeof options, 0, choices, 0, &rule, 1};
    vsl_compose_diagnostic diag;
    CHECK(!compose.run(ctx, inputs, 2, &options, &out, &diag));
    CHECK(!matches(out, low.data));
    doc.release(out);
    options.variant_count = 2;
    CHECK(compose.run(ctx, inputs, 2, &options, &out, NULL) == VSL_STATUS_CONFLICT && !out);
    options.variant_count = 1;
    CHECK(compose.run(ctx, inputs, 2, &options, &out, NULL) == VSL_STATUS_TYPE && !out);
    CHECK(compose.run(ctx, inputs, 2, &options, &out, &diag) == VSL_STATUS_TYPE && !out);
    CHECK(diag.rule_index == 0 && diag.report && diag.layer_index == SIZE_MAX);
    size_t count;
    vsl_schema_issue issue;
    CHECK(!schema.count(diag.report, &count) && count == 1);
    CHECK(!schema.at(diag.report, 0, &issue) && issue.code == VSL_SCHEMA_WRONG_KIND);
    CHECK(issue.expected_kind == VSL_VALUE_INT && issue.actual_kind == VSL_VALUE_STRING);
    schema.report_release(diag.report);
    rule.root = rule.type;
    CHECK(compose.run(ctx, inputs, 2, &options, &out, &diag) == VSL_STATUS_NOT_FOUND && !out && !diag.report);
    options.struct_size = 0;
    CHECK(compose.run(ctx, inputs, 2, &options, &out, NULL) == VSL_STATUS_BUFFER_TOO_SMALL && !out);
    doc.release(a);
    doc.release(b);
    schema.release(spec);
    return 0;
}

int main(void) {
    TABLE(base, VSL_MODULE_BASE);
    TABLE(doc, VSL_MODULE_DOCUMENT);
    TABLE(codec, VSL_MODULE_CODEC);
    TABLE(schema, VSL_MODULE_SCHEMA);
    TABLE(compose, VSL_MODULE_COMPOSE);
    CHECK(!doc.context_create(NULL, &ctx));
    CHECK(!layers() && !rules());
    doc.context_release(ctx);
    return 0;
}
