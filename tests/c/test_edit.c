#include <vsl/vsl_edit.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)
#define OK(x) do { vsl_status rc = (x); if (rc) { fprintf(stderr, "line %d: %s: %d\n", __LINE__, #x, (int)rc); return 1; } } while (0)
#define STR(x) {x, sizeof(x) - 1}
#define API(m,t) OK(vsl_get_api(2, VSL_MODULE_##m, sizeof(t), &(t)))

static vsl_base_api mem;
static vsl_document_api doc;
static vsl_codec_api codec;
static vsl_metadata_api meta;
static vsl_builder_api edit;
static vsl_patch_api patch;
static vsl_context* ctx;

static int same(const vsl_document* a, const vsl_document* b) {
    vsl_buffer *x, *y;
    vsl_bytes l, r;
    OK(codec.encode(a, 9, &x));
    OK(codec.encode(b, 9, &y));
    OK(mem.buffer_view(x, &l));
    OK(mem.buffer_view(y, &r));
    CHECK(l.size == r.size && !memcmp(l.data, r.data, l.size));
    mem.buffer_release(x);
    mem.buffer_release(y);
    return 0;
}

static int undo(const vsl_document* a, const vsl_document* b, uint32_t format) {
    vsl_buffer *forward, *backward, *bad = NULL;
    vsl_document *ab, *ba, *wrong = NULL;
    vsl_bytes f, r;
    OK(patch.diff(a, b, format, &forward));
    OK(mem.buffer_view(forward, &f));
    CHECK(f.size > 4);
    if (format == VSL_PATCH_DLT3) CHECK(!memcmp(f.data, "DLT3", 4));
    CHECK(patch.apply(ctx, b, format, &f, &wrong) == VSL_STATUS_CONFLICT && !wrong);
    CHECK(patch.invert(ctx, b, format, &f, &bad) == VSL_STATUS_CONFLICT && !bad);
    vsl_bytes short_input = {f.data, 3};
    CHECK(patch.apply(ctx, a, format, &short_input, &wrong) == VSL_STATUS_INVALID_DATA && !wrong);
    OK(patch.apply(ctx, a, format, &f, &ab));
    CHECK(!same(ab, b));
    OK(patch.invert(ctx, a, format, &f, &backward));
    mem.buffer_release(forward);
    vsl_buffer* snapshot;
    vsl_document* reopened;
    OK(codec.encode(ab, VSL_ENCODE_HASHES, &snapshot));
    OK(mem.buffer_view(snapshot, &r));
    OK(codec.decode(ctx, &r, &reopened));
    mem.buffer_release(snapshot);
    doc.release(ab);
    OK(mem.buffer_view(backward, &r));
    OK(patch.apply(ctx, reopened, format, &r, &ba));
    mem.buffer_release(backward);
    CHECK(!same(ba, a));
    doc.release(reopened);
    doc.release(ba);
    return 0;
}

static int golden(const vsl_document* a, uint32_t flags, size_t size, uint64_t hash) {
    vsl_buffer* buf;
    vsl_bytes bytes;
    OK(codec.encode(a, flags, &buf));
    OK(mem.buffer_view(buf, &bytes));
    uint64_t h = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < bytes.size; ++i) h = (h ^ bytes.data[i]) * UINT64_C(1099511628211);
    CHECK(bytes.size == size && h == hash);
    vsl_document *decoded, *view, *copy;
    vsl_builder* invalid = NULL;
    OK(codec.decode(ctx, &bytes, &decoded));
    OK(doc.open_view(ctx, buf, &view, NULL));
    mem.buffer_release(buf);
    CHECK(edit.begin(ctx, view, &invalid) == VSL_STATUS_UNSUPPORTED && !invalid);
    vsl_mount_info mount;
    vsl_entry_id root;
    OK(doc.child_at(view, 0, 0, &root));
    OK(meta.mount_at(view, root, 0, &mount));
    CHECK(mount.is_ref);
    OK(codec.materialize(ctx, view, &copy));
    doc.release(view);
    CHECK(!same(a, decoded) && !same(a, copy));
    doc.release(copy);
    doc.release(decoded);
    return 0;
}

int main(void) {
    API(BASE, mem);
    API(DOCUMENT, doc);
    API(CODEC, codec);
    API(METADATA, meta);
    API(BUILDER, edit);
    API(PATCH, patch);
    OK(doc.context_create(NULL, &ctx));
    const vsl_string source = STR("package /p\n!0 = [Doc]\n#[!0] Rows = [1, 2, 3]\n");
    vsl_document *a, *b, *c, *expanded, *round;
    OK(doc.parse(ctx, &source, &a, NULL));
    CHECK(!golden(a, 0, 1024, UINT64_C(0x1524f463be9f5fd)));
    CHECK(!golden(a, 9, 1280, UINT64_C(0xba8e604eceea443e)));
    CHECK(!golden(a, 15, 1840, UINT64_C(0xbccd4af969a39853)));
    vsl_buffer* text;
    vsl_bytes data;
    OK(codec.print(a, &text));
    OK(mem.buffer_view(text, &data));
    vsl_string printed = {(const char*)data.data, data.size};
    OK(doc.parse(ctx, &printed, &round, NULL));
    mem.buffer_release(text);
    CHECK(!same(a, round));
    doc.release(round);
    vsl_entry_id root, item;
    vsl_mount_info mount;
    OK(doc.child_at(a, 0, 0, &root));
    OK(doc.child_at(a, root, 1, &item));
    char name[5] = "xxxx";
    size_t n;
    CHECK(codec.format_head(a, root, name, 3, &n) == VSL_STATUS_BUFFER_TOO_SMALL && n == 4 && name[0] == 'x');
    OK(codec.format_head(a, root, name, 4, &n));
    CHECK(!strcmp(name, "Rows"));
    OK(meta.mount_at(a, root, 0, &mount));
    CHECK(mount.is_ref);
    OK(meta.expand(ctx, a, &expanded));
    vsl_entry_id other;
    OK(doc.child_at(expanded, 0, 0, &other));
    OK(meta.mount_at(expanded, other, 0, &mount));
    CHECK(!mount.is_ref && mount.name.size == 3 && !memcmp(mount.name.data, "Doc", 3));
    vsl_document_info info;
    OK(doc.info(expanded, &info));
    CHECK(!info.metadata_count);
    CHECK(!undo(a, expanded, VSL_PATCH_VSLD));
    CHECK(patch.diff(a, expanded, VSL_PATCH_DLT3, &text) == VSL_STATUS_UNSUPPORTED && !text);
    doc.release(expanded);
    vsl_builder* builder;
    vsl_edit_id list, id;
    OK(edit.begin(ctx, a, &builder));
    OK(edit.child_at(builder, 0, 0, &list));
    OK(edit.child_at(builder, list, 1, &id));
    vsl_scalar value = {VSL_VALUE_INT, -8, 0, {NULL, 0}};
    CHECK(edit.set_scalar(builder, list, &value) == VSL_STATUS_TYPE);
    OK(edit.set_scalar(builder, id, &value));
    OK(edit.freeze(builder, &b));
    vsl_entry_info row;
    OK(doc.read(a, item, &row));
    CHECK(row.int_value == 2);
    const vsl_string path = STR("/p/Rows/#1");
    OK(doc.find(b, &path, &other));
    OK(doc.read(b, other, &row));
    CHECK(row.int_value == -8);
    CHECK(!undo(a, b, VSL_PATCH_VSLD));
    CHECK(!undo(a, b, VSL_PATCH_DLT3));
    OK(edit.insert(builder, list, 3, a, item, &id));
    OK(edit.freeze(builder, &c));
    CHECK(!undo(b, c, VSL_PATCH_DLT3));
    CHECK(!undo(b, c, VSL_PATCH_VSLD));
    doc.release(c);
    OK(edit.erase(builder, list, 3));
    CHECK(edit.set_scalar(builder, id, &value) == VSL_STATUS_RANGE);
    OK(edit.freeze(builder, &c));
    CHECK(!same(b, c));
    doc.release(c);
    OK(edit.child_at(builder, list, 0, &id));
    value.kind = VSL_VALUE_STRING;
    char payload[] = "temp";
    value.string_value.data = payload;
    value.string_value.size = 4;
    OK(edit.set_scalar(builder, id, &value));
    payload[0] = 'x';
    OK(edit.freeze(builder, &c));
    OK(doc.child_at(c, 0, 0, &other));
    OK(doc.child_at(c, other, 0, &other));
    OK(doc.read(c, other, &row));
    CHECK(row.string_value.size == 4 && !memcmp(row.string_value.data, "temp", 4));
    doc.release(c);
    value.kind = VSL_VALUE_NULL;
    OK(edit.set_scalar(builder, id, &value));
    OK(edit.freeze(builder, &c));
    CHECK(codec.print(c, &text) == VSL_STATUS_UNSUPPORTED && !text);
    doc.release(c);
    edit.release(builder);
    OK(edit.begin(ctx, NULL, &builder));
    OK(edit.set_metadata(builder, a));
    OK(edit.insert(builder, 0, 0, a, root, &list));
    OK(edit.insert(builder, 0, 1, a, root, &id));
    doc.release(a);
    CHECK(edit.freeze(builder, &c) == VSL_STATUS_INVALID_DATA && !c);
    OK(edit.erase(builder, 0, 1));
    OK(edit.freeze(builder, &c));
    edit.release(builder);
    OK(doc.child_at(c, 0, 0, &root));
    OK(doc.read(c, root, &row));
    CHECK(row.child_count == 3);
    doc.release(c);
    doc.release(b);
    OK(edit.begin(ctx, NULL, &builder));
    const vsl_string rows = STR("Rows"), key = STR("X");
    OK(edit.append(builder, 0, &rows, VSL_BODY_LIST, NULL, &list));
    OK(edit.append(builder, list, NULL, VSL_BODY_OBJECT, NULL, &id));
    value.kind = VSL_VALUE_INT;
    value.int_value = 42;
    vsl_edit_id leaf;
    OK(edit.append(builder, id, &key, VSL_BODY_NONE, &value, &leaf));
    OK(edit.append(builder, list, NULL, VSL_BODY_NONE, &value, &leaf));
    const vsl_string expected = STR("Rows = [{ X = 42 }, 42]\n");
    OK(doc.parse(ctx, &expected, &a, NULL));
    doc.context_release(ctx);
    OK(edit.freeze(builder, &b));
    for (int i = 0; i < 1024; ++i) {
        value.int_value = i;
        OK(edit.append(builder, list, NULL, VSL_BODY_OBJECT, NULL, &id));
        OK(edit.append(builder, id, &key, VSL_BODY_NONE, &value, &leaf));
    }
    OK(edit.freeze(builder, &c));
    OK(doc.child_at(c, 0, 0, &root));
    OK(doc.child_at(c, root, 1025, &other));
    OK(doc.child_at(c, other, 0, &other));
    OK(doc.read(c, other, &row));
    CHECK(row.int_value == 1023);
    doc.release(c);
    edit.release(builder);
    CHECK(!same(a, b));
    doc.release(a);
    doc.release(b);
    return 0;
}
