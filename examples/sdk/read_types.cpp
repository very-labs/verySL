#include <vsl/vsl.hpp>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    std::ifstream file(argv[1], std::ios::binary);
    if (!file) return 1;
    std::string input(std::istreambuf_iterator<char>(file), {});
    using namespace vsl::sdk;
    vsl_base_api base;
    vsl_document_api docs;
    vsl_artifact_api artifacts;
    vsl_delivery_api delivery;
    vsl_schema_api schema;
    vsl_policy_api policy;
    if (load(base) || load(docs) || load(artifacts) || load(delivery) || load(schema) || load(policy)) return 1;
    owner ctx(docs.context_release);
    owner data(docs.release);
    owner spec(schema.release);
    if (docs.context_create(nullptr, ctx.put())) return 1;
    const auto type = text("Service");
    {
        owner bytes(base.buffer_release);
        owner artifact(artifacts.release);
        const vsl_bytes source{reinterpret_cast<const std::uint8_t*>(input.data()), input.size()};
        if (base.buffer_copy(&source, bytes.put()) || artifacts.open(ctx.get(), bytes.get(), artifact.put())) return 1;
        vsl_delivery_info info{};
        const auto path = text("settings.vsl");
        if (delivery.info(artifact.get(), &info) || view(info.package_name) != "/contracts" ||
            view(info.type) != view(type) || info.declaration_count != 4) return 1;
        if (delivery.schema(artifact.get(), spec.put()) || artifacts.find(artifact.get(), &path, data.put())) return 1;
    }
    vsl_entry_id root{};
    const auto config = text("/app/Config");
    owner report(schema.report_release);
    if (docs.find(data.get(), &config, &root) ||
        schema.check(spec.get(), &type, data.get(), root, 0, report.put())) return 1;
    std::size_t issues{};
    if (schema.count(report.get(), &issues)) return 1;
    if (issues) {
        vsl_schema_issue issue{};
        if (!schema.at(report.get(), 0, &issue)) std::cerr << view(issue.field) << ": " << issue.code << '\n';
        return 1;
    }
    owner result(docs.release);
    if (policy.apply(ctx.get(), spec.get(), &type, data.get(), root, result.put())) return 1;
    const auto limit = text("/app/Config/Backups/#1/Budget/Limit");
    vsl_entry_id id{};
    vsl_entry_info value{};
    if (docs.find(result.get(), &limit, &id) || docs.read(result.get(), id, &value)) return 1;
    std::cout << view(limit) << " = " << value.int_value << '\n';
    return value.int_value == 16 ? 0 : 1;
}
