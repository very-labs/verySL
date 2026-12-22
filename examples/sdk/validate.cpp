#include <vsl/vsl.hpp>
#include <iostream>

int main() {
    using namespace vsl::sdk;
    vsl_document_api docs{};
    vsl_schema_api schema{};
    vsl_shape_api shape{};
    vsl_compose_api compose{};
    if (load(docs) || load(schema) || load(shape) || load(compose)) return 1;

    owner ctx(docs.context_release);
    owner prototype(docs.release), base(docs.release), patch(docs.release);
    const auto spec = text("Settings { Limit = 0\nQueues = [{ Size = 0 }] }\n");
    const auto defaults = text("Config { Limit = 16\nQueues = [] }\n");
    const auto override_text = text("Config { Queues = [{ Size = 4 }, { Size = 2.5 }] }\n");
    if (docs.context_create(nullptr, ctx.put()) ||
        docs.parse(ctx.get(), &spec, prototype.put(), nullptr) ||
        docs.parse(ctx.get(), &defaults, base.put(), nullptr) ||
        docs.parse(ctx.get(), &override_text, patch.put(), nullptr)) return 2;

    owner compiled(schema.release);
    if (shape.compile(ctx.get(), prototype.get(), compiled.put())) return 3;
    const vsl_compose_rule rule{text("Config"), compiled.get(), text("Settings"), 0};
    const vsl_compose_options options{sizeof options, 0, nullptr, 0, &rule, 1};
    const vsl_document* layers[]{base.get(), patch.get()};
    owner result(docs.release);
    vsl_compose_diagnostic diag{};
    const auto status = compose.run(ctx.get(), layers, 2, &options, result.put(), &diag);
    owner report(schema.report_release, diag.report);
    if (status != VSL_STATUS_TYPE || result || !report) return 4;
    vsl_schema_issue issue{};
    if (schema.at(report.get(), 0, &issue) || issue.code != VSL_SCHEMA_WRONG_KIND) return 5;
    std::cout << "rejected: " << view(issue.field) << '\n';
    return view(issue.field) != "/Queues/1/Size";
}
