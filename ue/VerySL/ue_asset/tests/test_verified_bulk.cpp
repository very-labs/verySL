#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/ext/ue_asset/package_edit.hpp"
#include "vsl/text/parser.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace vsl;
using namespace vsl::ext::ue_asset;

namespace {
using Bytes = std::vector<u8>;

void require(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

Bytes fixture(i32 version = 1004, std::string type = "Texture2D") {
    const bool directory = version == 1002, soft = version == 1008;
    const bool target = type == "TextureRenderTarget2D";
    Bytes b;
    auto zeros = [&](size_t n) { b.resize(b.size() + n); };
    auto word = [&](i32 value = 0) {
        const size_t pos = b.size();
        zeros(4);
        std::memcpy(b.data() + pos, &value, 4);
        return pos;
    };
    auto wide = [&](i32 v = 0) { word(v); word(); };
    auto here = [&](size_t slot) {
        const auto n = i32(b.size());
        std::memcpy(b.data() + slot, &n, 4);
    };
    auto text = [&](std::string_view s) {
        word(i32(s.size() + 1));
        b.insert(b.end(), s.begin(), s.end());
        b.push_back(0);
    };
    std::vector<std::string> names{"None", "Package", "Class", "/Script/CoreUObject", "/Script/Engine", type, "T_Example"};
    if (directory) names.insert(names.end(), {"ExampleTag", "IntProperty"});
    if (soft) names.insert(names.end(), {"/Game/Example", "Example", "Target", "SoftObjectProperty"});
    word(i32(kUePackageMagic)); word(-8); word(864); word(522); word(version); word(); word(1);
    std::array<u8, 16> key;
    require(parse_ue_guid_to_disk(resolve_custom_version_key("UE5MainStream"), key), "version key");
    b.insert(b.end(), key.begin(), key.end()); word(directory ? 58 : 59);
    const auto total = word(); text("/Game/T_Example"); word();
    word(i32(names.size())); const auto names_pos = word();
    size_t paths = 0;
    if (soft) { word(1); paths = word(); }
    word(); word(); word();
    word(1); const auto exports = word(); word(2); const auto imports = word();
    const auto depends = word(); word(); const auto packages = word(), searchable = word(); word();
    zeros(32); word(1); word(1); word(i32(names.size()));
    for (int i = 0; i < 2; ++i) { word(5); zeros(10); }
    zeros(16); const auto registry = word(), bulk = word(); word(); word(); word(); word(-1);
    const auto preload = word(); word(i32(names.size())); const auto toc = word(-1); word(directory ? 0 : -1);
    here(names_pos);
    for (const auto& name : names) { text(name); word(); }
    if (soft) { here(paths); wide(7); wide(8); word(); }
    here(imports);
    wide(3); wide(1); word(); wide(soft ? 3 : 4); wide(); if (!directory) word();
    wide(3); wide(2); word(-1); wide(5); wide(); if (!directory) word();
    here(exports); word(-2); zeros(12); wide(6); word(11); wide(soft ? 41 : target ? 70 : 76);
    const auto offset = word(); word(); zeros(soft ? 24 : 36); word(1); if (!directory) word(); word(-1); zeros(16);
    here(depends); word(1); word(-2); here(packages); here(searchable); word();
    here(registry); const auto bits = word(); word(); word(); here(bits);
    word(2); word(3); word(); here(total); here(preload); here(offset);
    if (soft) {
        wide(9); wide(10); word(4); word(); zeros(1); word(); wide(); word();
        here(bulk); word(i32(kUePackageMagic)); return b;
    }
    if (target) {
        wide(); word(); zeros(50); wide(i32(b.size() + 8)); here(bulk);
        b.insert(b.end(), {0xb7,0x75,0x63,0x62,0x1e,0x23,0xba,0x6b});
        zeros(7); b.push_back(1); zeros(15); b.push_back(64);
        b.insert(b.end(), {0xaf,0x13,0x49,0xb9,0xf5,0xf9,0xa1,0xa6,0xa0,0x40,0x4d,0xea,0x36,0xdc,0xc9,0x49,
                           0x9b,0xcb,0x25,0xc9,0xad,0xc1,0x12,0xb7,0xcc,0x9a,0x93,0xca,0xe4,0x1f,0x32,0x62});
        word(i32(kUePackageMagic));
        return b;
    }
    wide(); word(); zeros(2); word(64); wide(1); wide(2);
    const Bytes hash{0x64,0x37,0xb3,0xac,0x38,0x46,0x51,0x33,0xff,0xb6,0x3b,0x75,0x27,0x3a,0x8d,0xb5,
                     0x48,0xc5,0x58,0x46,0x5d,0x79,0xdb,0x03,0xfd,0x35,0x9c,0x6c,0xd5,0xbd,0x9d,0x85};
    b.insert(b.end(), hash.begin(), hash.begin() + 20); wide(3);
    const auto field = word(); word(); zeros(6);
    if (directory) {
        here(toc); word(); word(1); b.insert(b.end(), hash.begin(), hash.begin() + 20);
        wide(i32(b.size() + 16 + 17)); wide(3);
    }
    here(bulk); here(field);
    b.insert(b.end(), {0xb7,0x75,0x63,0x62,0x80,0x01,0xa7,0xc6});
    for (u8 n : {1, 3, 67}) { zeros(7); b.push_back(n); }
    b.insert(b.end(), hash.begin(), hash.end()); b.insert(b.end(), {'a','b','c'}); word(i32(kUePackageMagic));
    return b;
}

RealPackageLayout inspect(const Bytes& b) {
    RealPackageLayout layout;
    std::string error;
    require(inspect_writable_package_layout(b, layout, error), error);
    return layout;
}

void import_payload(const Bytes& base) {
    std::string error;
    auto reflection = std::make_shared<BootstrapRegistry>();
    require(reflection->load_text(R"(package /ue/reflection
        Snapshot : /ue/bootstrap/reflection/UEReflection {
            Version = 4
            Types = [{ Path = "/Script/Engine.Texture", Kind = "Class" }]
        })", error), error);
    PackageReadOptions opts;
    opts.reflection = reflection;
    PackageImportReceipt receipt;
    Bytes output{42}, restored{42};
    i32 index = 17;
    auto prepare = [&](const Bytes& input) {
        return prepare_ue_reference_import(input, 0, "/Script/Engine.Texture", {}, output, index, receipt, error, opts);
    };
    require(!prepare(base) && !error.empty() && output == Bytes{42} && index == 17, "implicit payload relocation");
    opts.relocate_verified_bulk = true;
    const auto original = inspect(base);
    const auto start = original.bulk_data_start_offset;
    auto damaged = base;
    damaged[start + 64] ^= 1;
    require(!prepare(damaged) && !error.empty() && output == Bytes{42} && index == 17, "invalid import payload accepted");
    const bool directory = original.payload_toc_offset > 0;
    if (directory) {
        damaged = base;
        damaged[original.payload_toc_offset + 8] ^= 1;
        require(!prepare(damaged) && !error.empty() && output == Bytes{42} && index == 17, "invalid directory import accepted");
    }
    const bool imported = prepare(base);
    require(imported && index == -3, "payload import: " + error);
    const auto updated = inspect(output);
    const auto moved = updated.bulk_data_start_offset;
    const auto descriptor = (directory ? updated.payload_toc_offset : moved) - 14;
    i64 offset = 0;
    std::memcpy(&offset, output.data() + descriptor, 8);
    require(moved > start && offset == moved && std::ranges::equal(std::span(base).subspan(start), std::span(output).subspan(moved)),
            "import moved the payload without fixing its descriptor");
    if (directory) require(!std::memcmp(output.data() + updated.payload_toc_offset + 28, &moved, 8), "incorrect import directory offset");
    output[descriptor] ^= 1;
    require(!receipt.restore(output, restored, error) && restored == Bytes{42}, "foreign relocated import receipt");
    output[descriptor] ^= 1;
    require(receipt.restore(output, restored, error) && restored == base, "import payload reversal: " + error);
}

void reject(const Bytes& base) {
    const std::array<std::string, 1> names{"AdditionalTag"};
    Bytes bytes{42};
    std::vector<i32> indices{42};
    std::string error;
    PackageReadOptions opts;
    opts.relocate_verified_bulk = true;
    require(!append_ue_uasset_names(base, names, bytes, indices, error, opts) &&
            error.starts_with("cannot relocate absolute or unrecognized") && bytes == Bytes{42} &&
            indices == std::vector<i32>{42}, "unexpected relocation or error: " + error);
    PackageData pkg;
    require(read_ue_uasset(base, pkg, error) && !pkg.exports.empty(), error);
    ExportRewrite edit{pkg.exports.size() - 1, pkg.exports.back().raw_tail};
    edit.bytes.push_back(0);
    require(!rewrite_ue_uasset_exports(base, std::span(&edit, 1), bytes, error, opts) &&
            error.starts_with("cannot relocate absolute or unrecognized") && bytes == Bytes{42}, "unexpected export relocation");
}

void run(const Bytes& base) {
    auto layout = inspect(base);
    const size_t start = layout.bulk_data_start_offset;
    require(start >= 76 && start + 68 < base.size(), "expected local texture bulk");
    const std::array<std::string, 2> names{"ExampleTag", "IntProperty"};
    Bytes output{42};
    std::vector<i32> indices{42};
    std::string error;
    auto unchanged = [&] { return output == Bytes{42} && indices == std::vector<i32>{42}; };
    require(!append_ue_uasset_names(base, names, output, indices, error) && unchanged() &&
            error.starts_with("cannot relocate absolute or unrecognized"), "default protection");
    PackageReadOptions opts;
    opts.relocate_verified_bulk = true;
    for (size_t pos : {size_t(layout.bulk_data_start_pos), start-64, start-62, start-42, start-22, start-14, start-1,
                       start, start+4, start+8, start+15, start+23, start+31, start+63, start+64, base.size()-1}) {
        auto bad = base;
        bad[pos] ^= 1;
        require(!append_ue_uasset_names(bad, names, output, indices, error, opts) && unchanged(), "damaged source accepted at " + std::to_string(pos));
    }
    auto extended = base;
    extended.push_back(0);
    require(!append_ue_uasset_names(extended, names, output, indices, error, opts) && unchanged(), "trailing data");
    Bytes named;
    require(append_ue_uasset_names(base, names, named, indices, error, opts), error);
    auto check = [&](const Bytes& bytes) {
        const auto moved = inspect(bytes);
        const size_t target = moved.bulk_data_start_offset;
        require(target >= 14 && target < bytes.size() && target == start + (bytes.size() - base.size()), "target");
        require(!std::memcmp(bytes.data() + target - 14, &moved.bulk_data_start_offset, 8), "pointer");
        require(std::ranges::equal(std::span(bytes).subspan(target), std::span(base).subspan(start)), "payload bytes");
    };
    check(named);
    PackageData pkg;
    require(read_ue_uasset(named, pkg, error) && !pkg.exports.empty(), error);
    ExportRewrite edit{pkg.exports.size() - 1, pkg.exports.back().raw_tail};
    require(edit.bytes.size() >= 76, "texture tail");
    Bytes tag(29);
    std::memcpy(tag.data(), &indices[0], 4); std::memcpy(tag.data() + 8, &indices[1], 4);
    tag[16] = 4; tag[25] = 7;
    edit.bytes.insert(edit.bytes.end() - 76, tag.begin(), tag.end());
    const std::span<const ExportRewrite> edits(&edit, 1);
    require(!rewrite_ue_uasset_exports(named, edits, output, error) && output == Bytes{42}, "default rewrite");
    for (size_t back : {14, 42, 58, 65}) {
        edit.bytes[edit.bytes.size() - back] ^= 1;
        require(!rewrite_ue_uasset_exports(named, edits, output, error, opts) && output == Bytes{42}, "changed bulk or GUID");
        edit.bytes[edit.bytes.size() - back] ^= 1;
    }
    require(rewrite_ue_uasset_exports(named, edits, output, error, opts), error);
    check(output);
    require(read_ue_uasset(output, pkg, error), error);
    edit.bytes = pkg.exports.back().raw_tail;
    edit.bytes.erase(edit.bytes.end() - 105, edit.bytes.end() - 76);
    Bytes restored;
    require(rewrite_ue_uasset_exports(output, edits, restored, error, opts) && restored == named, "shrink roundtrip: " + error);
}

void empty_target() {
    auto original = fixture(1004, "TextureRenderTarget2D");
    const std::array<std::string, 1> names{"AdditionalTag"};
    Bytes moved;
    std::vector<i32> indices;
    std::string error;
    PackageReadOptions options;
    require(!append_ue_uasset_names(original, names, moved, indices, error, options), "unverified render target relocation");
    options.relocate_verified_bulk = true;
    require(append_ue_uasset_names(original, names, moved, indices, error, options), "empty render target: " + error);
    const auto start = inspect(moved).bulk_data_start_offset;
    i64 offset = 0;
    std::memcpy(&offset, moved.data() + start - 8, sizeof(offset));
    require(offset == start && std::ranges::equal(std::span(original).last(68), std::span(moved).last(68)), "empty payload pointer");
    const size_t bulk = inspect(original).bulk_data_start_offset;
    for (const auto pos : {bulk - 58, bulk - 16, bulk - 8, bulk + 36}) {
        original[pos] ^= 1;
        reject(original);
        original[pos] ^= 1;
    }
}

void blocks() {
    auto b = fixture(1004, "TextureCube");
    const auto start = size_t(inspect(b).bulk_data_start_offset);
    b.resize(start);
    const Bytes hash{0x82,0xb5,0x74,0x3f,0xf5,0xa4,0x6f,0x95,0x95,0x27,0x42,0xa8,0xbc,0x80,0x59,0xa7,
                     0xd7,0xce,0,0xa6,0x18,0x7a,0x1b,0xc1,0x42,0x4f,0x49,0xb8,0x57,0xd5,0x6f,0xc2};
    std::copy_n(hash.begin(), 20, b.end() - 42);
    b[start - 22] = 17;
    b.insert(b.end(), {0xb7,0x75,0x63,0x62,0xed,0xd4,0x93,0x2c,4,0,0,4,0,0,0,2});
    b.resize(b.size() + 7); b.push_back(17); b.resize(b.size() + 7); b.push_back(83);
    b.insert(b.end(), hash.begin(), hash.end());
    b.insert(b.end(), {0,0,0,10,0,0,0,1,0x16,0,1,0,0x50,0,0,0,0,0,1,0xc1,0x83,0x2a,0x9e});
    run(b);
    b[start + 67] = 9;
    reject(b);
    const std::array<u8, 4> crc{0xaa, 0x74, 0xe9, 0xfc};
    std::copy(crc.begin(), crc.end(), b.begin() + start + 4);
    reject(b);
}

void directory_receipt() {
    const auto b = fixture(1002);
    reject(b);
    import_payload(b);
    std::string error;
    PackageData pkg;
    require(read_ue_uasset(b, pkg, error), error);
    ExportRewrite edit{0, pkg.exports[0].raw_tail};
    Bytes tag(29);
    tag[0] = 7; tag[8] = 8; tag[16] = 4; tag[25] = 3;
    edit.bytes.insert(edit.bytes.begin(), tag.begin(), tag.end());
    PackageEditReceipt receipt;
    PackageReadOptions opts;
    opts.receipt = &receipt;
    opts.relocate_verified_bulk = true;
    Bytes output{42};
    std::vector<i32> indices{42};
    const std::array<std::string, 1> names{"AdditionalTag"};
    require(!append_ue_uasset_names(b, names, output, indices, error, opts) && output == Bytes{42} &&
            indices == std::vector<i32>{42}, "standalone name growth cannot capture directory bias");
    auto corrupt = b;
    corrupt[inspect(b).payload_toc_offset + 8] ^= 1;
    require(!rewrite_ue_uasset_exports(corrupt, std::span(&edit, 1), output, error, opts) && output == Bytes{42}, "directory identity");
    require(rewrite_ue_uasset_exports(b, std::span(&edit, 1), output, error, opts), error);
    const auto layout = inspect(output);
    require(!std::memcmp(output.data() + layout.payload_toc_offset + 28, &layout.bulk_data_start_offset, 8), "directory mismatch");
    require(read_ue_uasset(output, pkg, error), error);
    edit.bytes = pkg.exports[0].raw_tail;
    edit.bytes.erase(edit.bytes.begin(), edit.bytes.begin() + tag.size());
    opts.receipt = nullptr;
    opts.undo = &receipt;
    Bytes restored;
    require(rewrite_ue_uasset_exports(output, std::span(&edit, 1), restored, error, opts) && restored == b, "directory undo: " + error);
    auto tagged = output;
    const i64 directory = layout.bulk_data_start_offset - 17;
    std::memcpy(tagged.data() + layout.payload_toc_offset + 28, &directory, 8);
    opts.undo = nullptr;
    opts.receipt = &receipt;
    edit.new_names = {std::string(tag.size() - 9, 'A')};
    require(rewrite_ue_uasset_exports(tagged, std::span(&edit, 1), output, error, opts) && output.size() == tagged.size(),
            "balanced export and name edits: " + error);
    require(read_ue_uasset(output, pkg, error) && pkg.names.back() == edit.new_names.front(), error);
    edit.new_names.clear();
    edit.bytes = pkg.exports[0].raw_tail;
    edit.bytes.insert(edit.bytes.begin(), tag.begin(), tag.end());
    opts.receipt = nullptr;
    opts.undo = &receipt;
    require(rewrite_ue_uasset_exports(output, std::span(&edit, 1), restored, error, opts) && restored == tagged,
            "directory bias with zero net size change: " + error);
}

void soft_paths() {
    const auto b = fixture(1008, "Object");
    std::string error;
    PackageData pkg;
    require(read_ue_uasset(b, pkg, error) && pkg.soft_object_paths == std::vector<std::string>{"/Game/Example.Example"}, error);
    const auto edit_value = [&](std::string_view target, ExportRewrite& edit) {
        auto parsed = text::parse_text("Value = \"" + std::string(target) + "\"");
        const auto& model = parsed.model;
        return !parsed.diags.has_errors() && prepare_field_edit(pkg, 0, {"Target", -1, "SoftObjectProperty", model,
            model.value_of_entry(model.root_entries.at(0))}, edit, error);
    };
    ExportRewrite edit;
    require(!edit_value("/Game/Missing.Missing", edit), "unresolved soft path");
    require(edit_value("", edit) && edit.append_null_path, "append empty path: " + error);
    PackageEditReceipt receipt;
    PackageReadOptions opts;
    opts.receipt = &receipt;
    Bytes output, restored{42};
    require(rewrite_ue_uasset_exports(b, std::span(&edit, 1), output, error, opts), error);
    require(output.size() == b.size() + 20 && read_ue_uasset(output, pkg, error) &&
            pkg.soft_object_paths == std::vector<std::string>{"/Game/Example.Example", ""} && pkg.exports[0].raw_tail.at(25) == 1,
            "soft path relocation: " + error);
    require(!rewrite_ue_uasset_exports(output, std::span(&edit, 1), restored, error) && restored == Bytes{42}, "duplicate empty path");
    require(edit_value("/Game/Example.Example", edit) && !edit.append_null_path, error);
    opts.receipt = nullptr;
    opts.undo = &receipt;
    auto changed = output;
    changed.back() ^= 1;
    require(!rewrite_ue_uasset_exports(changed, std::span(&edit, 1), restored, error, opts) && restored == Bytes{42}, "foreign receipt");
    require(rewrite_ue_uasset_exports(output, std::span(&edit, 1), restored, error, opts) && restored == b, "soft path undo: " + error);
}
}

int main(int argc, char** argv) try {
    auto sample = fixture();
    run(sample);
    import_payload(sample);
    run(fixture(1004, "VolumeTexture"));
    empty_target();
    blocks();
    directory_receipt();
    soft_paths();
    const auto layout = inspect(sample);
    sample[layout.bulk_data_start_offset + 64] ^= 1;
    reject(sample);
    sample[layout.bulk_data_start_offset + 64] ^= 1;
    sample[layout.import_offset + 40 + 8] = 1;
    reject(sample);
    bool negative = false;
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--reject") { negative = true; continue; }
        std::ifstream file(std::filesystem::path(argv[i]), std::ios::binary);
        require(bool(file), "cannot open input");
        const Bytes input(std::istreambuf_iterator<char>(file), {});
        if (negative) reject(input);
        else run(input);
    }
    std::cout << "verified bulk: fixture + " << argc - 1 - int(negative) << " samples\n";
} catch (const std::exception& ex) {
    std::cerr << ex.what() << '\n';
    return 1;
}
