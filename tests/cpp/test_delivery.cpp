#include <vsl/model/xxh3.hpp>
#include <vsl/vsl.hpp>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(int argc, char** argv) {
    using namespace vsl::sdk;
    CHECK(argc == 2);
    std::ifstream file(argv[1], std::ios::binary);
    std::string input(std::istreambuf_iterator<char>(file), {});
    CHECK(input.size() > 64 && input.starts_with("VSLA0002"));
    CHECK(input.find("not-for-delivery") == input.npos && input.find("Unused") == input.npos);
    vsl_base_api base;
    vsl_document_api docs;
    vsl_artifact_api artifacts;
    vsl_delivery_api delivery;
    vsl_schema_api schema;
    vsl_policy_api policy;
    CHECK(!load(base) && !load(docs) && !load(artifacts) && !load(delivery) && !load(schema) && !load(policy));
    owner ctx(docs.context_release);
    owner artifact(artifacts.release);
    CHECK(!docs.context_create(nullptr, ctx.put()));
    const auto open = [&](const std::string& content) -> vsl_status {
        owner bytes(base.buffer_release);
        const vsl_bytes data{reinterpret_cast<const std::uint8_t*>(content.data()), content.size()};
        if (auto s = base.buffer_copy(&data, bytes.put())) return s;
        return artifacts.open(ctx.get(), bytes.get(), artifact.put());
    };
    CHECK(!open(input));
    std::size_t count{};
    CHECK(!artifacts.count(artifact.get(), &count) && count == 1);
    owner spec(schema.release), other(schema.release);
    CHECK(!delivery.schema(artifact.get(), spec.put()) && !delivery.schema(artifact.get(), other.put()));
    artifact.reset();
    other.reset();
    const auto type = text("Service");
    const vsl_string path[]{text("Backups"), text("*"), text("Budget"), text("Limit")};
    vsl_field_policy field{};
    CHECK(!policy.field(spec.get(), &type, path, 4, &field));
    CHECK((field.flags & VSL_FIELD_RANGE) && field.fallback.int_value == 16);
    const auto bad = text("Test { Primary { Budget {} }\nBackups = [{ Budget { Limit = 65 } }]\nLabel {} }\n");
    owner doc(docs.release), result(docs.release);
    vsl_entry_id root{};
    CHECK(!docs.parse(ctx.get(), &bad, doc.put(), nullptr) && !docs.child_at(doc.get(), 0, 0, &root));
    owner report(schema.report_release);
    CHECK(!schema.check(spec.get(), &type, doc.get(), root, 0, report.put()));
    vsl_schema_issue issue{};
    CHECK(!schema.count(report.get(), &count) && count == 1 && !schema.at(report.get(), 0, &issue));
    CHECK(issue.code == VSL_SCHEMA_OUT_OF_RANGE && view(issue.field) == "/Backups/0/Budget/Limit");
    CHECK(policy.apply(ctx.get(), spec.get(), &type, doc.get(), root, result.put()) == VSL_STATUS_TYPE && !result);
    const auto good = text("Test { Primary { Budget {} }\nBackups = [{ Budget { Limit = 20 } }]\nLabel {} }\n");
    CHECK(!docs.parse(ctx.get(), &good, doc.put(), nullptr) && !docs.child_at(doc.get(), 0, 0, &root));
    CHECK(!policy.apply(ctx.get(), spec.get(), &type, doc.get(), root, result.put()));
    spec.reset();
    vsl_entry_id id{};
    vsl_entry_info info{};
    const auto primary = text("/Test/Primary/Budget/Limit"), backup = text("/Test/Backups/#0/Budget/Limit");
    const auto label = text("/Test/Label/Name"), note = text("/Test/Primary/Note");
    CHECK(docs.find(doc.get(), &primary, &id) == VSL_STATUS_NOT_FOUND);
    CHECK(!docs.find(result.get(), &primary, &id) && !docs.read(result.get(), id, &info) && info.int_value == 16);
    CHECK(!docs.find(result.get(), &backup, &id) && !docs.read(result.get(), id, &info) && info.int_value == 20);
    CHECK(!docs.find(result.get(), &label, &id) && !docs.read(result.get(), id, &info) && view(info.string_value) == "local");
    CHECK(docs.find(result.get(), &note, &id) == VSL_STATUS_NOT_FOUND);

    const auto reject = [&](std::string bytes) {
        const auto hash = vsl::xxh3_64(std::string_view(bytes).substr(16));
        for (unsigned i = 0; i < 8; ++i) bytes[8+i] = static_cast<char>(hash >> (i*8));
        return open(bytes) == VSL_STATUS_INVALID_DATA && !artifact;
    };
    CHECK(reject(input + 'x') && reject(input.substr(0, input.size()-1)));
    auto broken = input;
    broken.back() ^= 1;
    CHECK(reject(broken));
    broken = input;
    broken[broken.size()-20] = 3;
    CHECK(reject(broken));
    broken = input;
    broken[broken.size()-20] = 0;
    CHECK(reject(broken));
    const vsl_context_options limits{sizeof limits, 0, 0, 1024};
    CHECK(!docs.context_create(&limits, ctx.put()));
    CHECK(open(input) == VSL_STATUS_RANGE && !artifact);
    return 0;
}
