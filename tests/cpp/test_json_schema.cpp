#include "vsl/json/json.hpp"
#include "vsl/sema/json_schema.hpp"
#include "vsl/text/parser.hpp"

#include <cstdlib>
#include <iostream>
#include <string>

static void check(bool ok, const char* msg) {
    if (!ok) {
        std::cerr << "FAIL: " << msg << "\n";
        std::exit(1);
    }
}

static double as_num(const vsl::json::Value* v) {
    check(v != nullptr, "number present");
    if (v->kind == vsl::json::Value::Kind::Int) return static_cast<double>(v->i);
    if (v->kind == vsl::json::Value::Kind::UInt) return static_cast<double>(v->u);
    return v->f;
}

int main() {
    const std::string_view src =
        "package /demo/schema\n"
        "Queue {\n"
        "  #[Range{ min = 1, max = 64 }]\n"
        "  Size : Int\n"
        "  #[Optional, Length{ min = 1, max = 32 }]\n"
        "  Name : Text\n"
        "}\n"
        "Service {\n"
        "  Queues : [Queue]\n"
        "}\n";

    auto parsed = vsl::text::parse_text(src);
    check(!parsed.diags.has_errors(), "parse schema");

    const std::string out = vsl::sema::export_json_schema(parsed.model, "Demo");
    vsl::json::Value doc;
    std::string err;
    check(vsl::json::parse(out, doc, err) && err.empty(), "parse emitted json schema");
    check(doc.get("$schema") != nullptr, "$schema present");
    check(doc.get("title") != nullptr && doc.get("title")->s == "Demo", "title matches");

    const auto* defs = doc.get("$defs");
    check(defs != nullptr, "$defs present");
    const auto* queue = defs->get("Queue");
    check(queue != nullptr, "Queue def present");
    const auto* qprops = queue->get("properties");
    check(qprops != nullptr, "Queue properties present");
    check(qprops->get("Size")->get("type")->s == "integer", "Size integer");
    check(as_num(qprops->get("Size")->get("minimum")) == 1.0, "Size min");
    check(as_num(qprops->get("Size")->get("maximum")) == 64.0, "Size max");
    check(qprops->get("Name")->get("type")->s == "string", "Name string");
    check(qprops->get("Name")->get("minLength")->i == 1, "Name minLength");
    check(qprops->get("Name")->get("maxLength")->i == 32, "Name maxLength");

    const auto* qreq = queue->get("required");
    check(qreq != nullptr && qreq->a.size() == 1 && qreq->a[0].s == "Size", "required=[Size]");

    const auto* svc = defs->get("Service");
    check(svc != nullptr, "Service def present");
    const auto* qs = svc->get("properties")->get("Queues");
    check(qs != nullptr && qs->get("type")->s == "array", "Queues array");
    check(qs->get("items")->get("$ref")->s == "#/$defs/Queue", "Queues items $ref");

    std::cout << "test_json_schema: ok\n";
    return 0;
}
