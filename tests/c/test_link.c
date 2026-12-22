#include <vsl/vsl_link.h>
#include <vsl/vsl_workspace.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)
#define TABLE(name, id) CHECK(!vsl_get_api(VSL_API_MAJOR, id, sizeof name, &name))
#define STR(x) {x, sizeof(x) - 1}

int main(void) {
    vsl_base_api base;
    vsl_document_api doc;
    vsl_package_api package;
    vsl_snapshot_api snap;
    vsl_workspace_api work;
    vsl_link_api link;
    TABLE(base, VSL_MODULE_BASE);
    TABLE(doc, VSL_MODULE_DOCUMENT);
    TABLE(package, VSL_MODULE_PACKAGE);
    TABLE(snap, VSL_MODULE_SNAPSHOT);
    TABLE(work, VSL_MODULE_WORKSPACE);
    TABLE(link, VSL_MODULE_LINK);
    const vsl_package_input inputs[] = {
        {STR("main"), STR("/game/scene"), VSL_PACKAGE_TEXT},
        {STR("common"), STR("/game/scene"), VSL_PACKAGE_TEXT},
        {STR("config"), STR("/game/data"), VSL_PACKAGE_TEXT},
        {STR("more"), STR("/other"), VSL_PACKAGE_TEXT},
        {STR("ancestor"), STR("/game"), VSL_PACKAGE_TEXT},
        {STR("namespace"), STR("/game/scene/Config"), VSL_PACKAGE_TEXT}
    };
    const char* text[] = {
        "using /game/data\nusing /other\nusing /missing\n"
        "A {\n Health = 100\n B {\n Health = 200\n C {\n Health = 300\n"
        "Self = .Health\nOuter = ..Health\nExact = ../../Health\nNear = Health\n"
        "Imported = Config.Rows.#1.`X/Y`\n Local = ./Common\n Blocked = Health.Bad\n}\n}\n}\n"
        "Path = /game/data/Config/Rows/#0/Value\nPeer = ../data/Config/Rows/#0/Value\n"
        "Bad = Config.Rows.#4\n Wrong = Config.Rows.Value\n Missing = Unknown\n Clash = Collision\n"
        "Computed = ${Common}\n Pipeline -> Common\n Scalar : External = 1\n Escape = ../../../X\n",
        "Common = 77\nNoLeak = Config\nNested { Check = ..Global }\n",
        "Config { Rows = [{ Value = 3 }, { `X/Y` = 4 }] }\nCollision = 5\n",
        "Collision = 8\n", "Global = 88\n", "Inner = 9\n"
    };
    vsl_context* ctx;
    vsl_snapshot* snapshot;
    vsl_workspace* workspace;
    vsl_buffer* pack;
    CHECK(!doc.context_create(NULL, &ctx));
    CHECK(!snap.create(NULL, 0, &snapshot));
    CHECK(!work.create(snapshot, &workspace));
    snap.release(snapshot);
    for (size_t i = 0; i < 6; ++i) {
        vsl_bytes bytes = {(const uint8_t*)text[i], strlen(text[i])};
        CHECK(!work.put(workspace, &inputs[i].path, &bytes));
    }
    CHECK(!work.freeze(workspace, &snapshot, &pack));
    work.release(workspace);
    base.buffer_release(pack);
    vsl_package* pkg;
    vsl_package_diagnostic diag;
    CHECK(!package.create(ctx, snapshot, inputs, 6, &pkg, &diag));
    snap.release(snapshot);
    doc.context_release(ctx);
    vsl_links* links;
    CHECK(link.scan(pkg, 0, &links) == VSL_STATUS_ARGUMENT && !links);
    CHECK(link.scan(pkg, 256, &links) == VSL_STATUS_UNSUPPORTED && !links);
    CHECK(!link.scan(pkg, VSL_LINK_TYPE, &links));
    size_t total, errors;
    CHECK(!link.count(links, &total, &errors) && total == 1 && errors == 1);
    link.release(links);
    CHECK(!link.scan(pkg, VSL_LINK_DEFAULT, &links));
    package.release(pkg);
    CHECK(!link.count(links, &total, &errors));
    const struct { const char* text; vsl_status status; int value; } expected[] = {
        {"/game/data", 0, 0}, {"/other", 0, 0}, {"/missing", VSL_STATUS_NOT_FOUND, 0},
        {".Health", 0, 300}, {"..Health", 0, 200}, {"../../Health", 0, 100}, {"Health", 0, 300},
        {"Config.Rows.#1.`X/Y`", 0, 4}, {"./Common", 0, 77}, {"Health.Bad", VSL_STATUS_TYPE, 0},
        {"/game/data/Config/Rows/#0/Value", 0, 3}, {"../data/Config/Rows/#0/Value", 0, 3},
        {"Config.Rows.#4", VSL_STATUS_RANGE, 0}, {"Config.Rows.Value", VSL_STATUS_TYPE, 0},
        {"Unknown", VSL_STATUS_NOT_FOUND, 0}, {"Collision", VSL_STATUS_CONFLICT, 0},
        {"Common", 0, 77}, {"Common", 0, 77}, {"../../../X", VSL_STATUS_RANGE, 0},
        {"Config", VSL_STATUS_NOT_FOUND, 0}, {"..Global", 0, 88}
    };
    CHECK(total == sizeof expected / sizeof *expected && errors == 8);
    vsl_binding row;
    for (size_t i = 0; i < total; ++i) {
        CHECK(!link.at(links, i, &row));
        CHECK(row.reference.size == strlen(expected[i].text));
        CHECK(!memcmp(row.reference.data, expected[i].text, row.reference.size));
        CHECK(row.status == expected[i].status && row.source.input_index == (i >= total - 2));
        CHECK(row.length == row.reference.size);
        CHECK((size_t)row.offset + row.length <= strlen(text[row.source.input_index]));
        CHECK(!memcmp(text[row.source.input_index] + row.offset, row.reference.data, row.length));
        if (i == 16) CHECK(row.role == VSL_LINK_EVAL);
        if (i == 17) CHECK(row.role == VSL_LINK_TARGET);
        if (!expected[i].value) {
            CHECK(!row.target.entry && row.target.input_index == SIZE_MAX);
            continue;
        }
        vsl_package_source source;
        vsl_document* origin;
        CHECK(!link.document(links, row.target.input_index, &source, &origin));
        vsl_entry_info info;
        CHECK(!doc.read(origin, row.target.entry, &info) && info.int_value == expected[i].value);
        doc.release(origin);
    }
    CHECK(link.at(links, total, &row) == VSL_STATUS_RANGE);
    link.release(links);
    return 0;
}
