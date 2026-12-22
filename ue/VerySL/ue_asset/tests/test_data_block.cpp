#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/text/parser.hpp"
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace vsl;
using namespace vsl::ext::ue_asset;
using json::Value;

int main(int argc, char** argv) {
    std::string err;
    auto check = [&](bool ok) { if (!ok) throw std::runtime_error("data block check failed " + err); };
    std::vector<u8> bytes;
    if (argc == 2 && std::string(argv[1]) == "--audit") {
        std::string line;
        size_t blocks = 0;
        while (std::getline(std::cin, line)) {
            Value data;
            std::vector<u8> restored;
            check(json::parse(line, data, err) && read_data_block(data, bytes, err) &&
                  write_data_block(data, bytes, err) && read_data_block(data, restored, err) && restored == bytes);
            ++blocks;
        }
        std::cout << "blocks=" << blocks << '\n';
        return blocks ? 0 : 1;
    }
    const std::vector<u8> abc{'a','b','c'};
    for (auto data : {Value::string("YWJj"), Value::string("Base64:YWJj"),
                      Value::object({{"Base64", Value::string("YWJj")}}),
                      Value::object({{"Base64", Value::array({Value::string("Y"), Value::string("WJj")})}})}) {
        check(read_data_block(data, bytes, err) && bytes == abc);
        check(write_data_block(data, abc, err) && read_data_block(data, bytes, err) && bytes == abc);
    }
    for (auto s : {"Y", "a===", "=abc", "YQ=A", "YWJ!", "YR==", "YWK="})
        check(!read_data_block(Value::string(s), bytes, err) && bytes == abc);
    auto data = Value::object({{"Digest", Value::string("")}, {"Other", Value::integer(42)}});
    check(!read_data_block(Value::object({{"Base64", Value::array({Value::integer(1)})}}), bytes, err) && bytes == abc);
    check(write_data_block(data, abc, err) && data.get("Digest")->s == "a9993e364706816aba3e25717850c26c9cd0d89d");
    data.set("Base64", Value::string("AA=="));
    check(!read_data_block(data, bytes, err) && bytes == abc);
    for (size_t n = 0; n < 260; ++n) {
        std::vector<u8> input(n);
        for (size_t i = 0; i < n; ++i) input[i] = u8(i);
        check(write_data_block(data, input, err) && read_data_block(data, bytes, err) && bytes == input);
        check(data.get("Base64")->a.size() == (n + 89) / 90 && data.get("Other")->i == 42);
        if (n == 256) check(data.get("Digest")->s == "4916d6bdb7f78e6803698cab32d1586ea457dfc8");
    }
    CodecRegistry codecs;
    check(codecs.load_schema_text(R"(package /test
Sample : CodecSchema {
    TargetClass = /Script/Test.Sample
    Count : CodecField { Wire = .IntProperty }
    Mode : CodecField { Wire = .ByteProperty }
}
Label : CodecSchema {
    TargetClass = /Script/Test.Label
    Text : CodecField { Wire = .StrProperty }
}
Nested : CodecSchema {
    TargetClass = /Script/Test.Nested
    Items : CodecField {
        Wire = .MapProperty
        Key { Wire = .ByteProperty }
        Value { Wire = .ArrayProperty, Element { Wire = .ByteProperty } }
    }
}
)", err));
    auto label = text::parse_text("package /ue/decoded/Label\nLabel { Text = \"\u4E2D😀\" }\n");
    Model decoded;
    check(codecs.encode_tail("/Script/Test.Label", label.model, {}, bytes, err));
    check(bytes == std::vector<u8>{252,255,255,255,45,78,61,216,0,222,0,0});
    check(codecs.decode_tail("/Script/Test.Label", bytes, {}, decoded, err) && decoded.structural_equals(label.model));
    const std::vector<u8> nested{1,0,0,0,7,2,0,0,0,8,9};
    check(codecs.decode_tail("/Script/Test.Nested", nested, {}, decoded, err));
    check(codecs.encode_tail("/Script/Test.Nested", decoded, {}, bytes, err) && bytes == nested);
    PackageData pkg;
    pkg.summary.ue5_version = 1010;
    pkg.names = {"None"};
    pkg.imports.resize(2);
    pkg.imports[0].object_name = "Sample";
    pkg.imports[0].outer_index = -2;
    pkg.imports[1].object_name = "/Script/Test";
    ExportEntry exp{};
    exp.class_index = -1;
    std::vector<u8> raw(8 + 20, 0);
    raw[8] = 1;
    raw[12] = 123;
    raw.insert(raw.end(), {42,0,0,0,1});
    check(write_data_block(data, raw, err));
    Model model;
    check(decode_export_data(codecs, pkg, exp, data, model, err));
    auto edit = text::parse_text("package /ue/decoded/Sample\nSample { Count = 123, Mode = 2 }\n");
    check(!edit.diags.has_errors() && rewrite_export_data(codecs, pkg, exp, data, edit.model, err));
    raw[28] = 123;
    raw.back() = 2;
    check(read_data_block(data, bytes, err) && bytes == raw);
    auto invalid = text::parse_text("package /ue/decoded/Sample\nSample { Count = 123, Mode = 256 }\n");
    auto saved = json::dump(data);
    check(!rewrite_export_data(codecs, pkg, exp, data, invalid.model, err) && saved == json::dump(data));
    auto overflow = text::parse_text("package /ue/decoded/Sample\nSample { Count = 3000000000, Mode = 2 }\n");
    check(!codecs.encode_tail("/Script/Test.Sample", overflow.model, {}, bytes, err));
    auto bad_digest = data;
    bad_digest.set("Digest", json::Value::number(123));
    check(!read_data_block(bad_digest, bytes, err) && err == "Data.Digest mismatch");
}
