#include "vsl/ext/ue_asset/data_block.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace vsl;
using namespace vsl::ext::ue_asset;
namespace {
using Bytes = std::vector<u8>;
constexpr std::array<std::string_view, 12> classes{
    "Engine.AssetImportData", "InterchangeEngine.InterchangeAssetImportData", "UnrealEd.FbxStaticMeshImportData",
    "UnrealEd.FbxSkeletalMeshImportData", "UnrealEd.FbxAnimSequenceImportData", "AlembicLibrary.AbcAssetImportData",
    "RigVMDeveloper.RigVMLink", "RigVM.RigVM", "ControlRig.RigHierarchy", "NNE.NNEModelData",
    "Landscape.LandscapeHeightmapTextureEdgeFixup", "InterchangeFactoryNodes.InterchangeTexture2DFactoryNode"};

void check(bool ok, std::string_view why) {
    if (!ok) throw std::runtime_error(std::string(why));
}

PackageData fixture(std::string_view path) {
    PackageData pkg;
    pkg.names = {"None", "Bone", "Root"};
    pkg.imports.resize(2);
    pkg.imports[0].class_name = "Package";
    pkg.imports[0].object_name = "/Script/" + std::string(path.substr(0, path.find('.')));
    pkg.imports[1].class_name = "Class";
    pkg.imports[1].outer_index = -1;
    pkg.imports[1].object_name = path.substr(path.find('.') + 1);
    pkg.exports.emplace_back().class_index = -2;
    return pkg;
}

void imports() {
    for (std::size_t i = 0; i < 6; ++i) {
        auto pkg = fixture(classes[i]);
        auto& e = pkg.exports.front();
        pkg.summary.ue5_version = 1009;
        std::string error;
        TaggedPropertyBlock block;
        std::span<const u8> tail;
        SpecialExport special;
        e.raw_tail = encode_fstring_bytes(R"([{"RelativeFilename":"示例"}])");
        auto start = e.raw_tail.size();
        e.raw_tail.resize(start + 12);
        check(read_special_export(pkg, e, e.raw_tail, special, error) && !special.complete &&
              special.bytes_consumed == start && special.fields.get("Json"), "missing import prefix");
        check(read_export_properties(pkg, e, e.raw_tail, block, tail, error) && block.bytes_consumed == 8 &&
              tail.size() == 4 && tail.data() == e.raw_tail.data() + start + 8, "incorrect implicit script offset");
        pkg.summary.ue5_version = 1012;
        e.raw_tail.push_back(0);
        e.script_start_offset = start;
        e.script_end_offset = start + 9;
        check(read_export_properties(pkg, e, e.raw_tail, block, tail, error) && tail.size() == 4, "explicit offset");
        ++e.script_start_offset;
        check(!read_export_properties(pkg, e, e.raw_tail, block, tail, error), "wrong prefix size accepted");
        --e.script_start_offset;
        ++e.script_end_offset;
        check(!read_export_properties(pkg, e, e.raw_tail, block, tail, error), "wrong end accepted");
        e.script_start_offset = e.script_end_offset = 0;
        e.raw_tail[start - 1] = 1;
        check(!read_export_properties(pkg, e, e.raw_tail, block, tail, error), "unterminated prefix accepted");
        e.raw_tail.assign(13, 0);
        check(!read_export_properties(pkg, e, e.raw_tail, block, tail, error), "missing prefix accepted");
        pkg.summary.package_flags = 0x80000000u;
        check(read_export_properties(pkg, e, e.raw_tail, block, tail, error), "editor filtered");
    }
}

void links() {
    auto pkg = fixture(classes[6]);
    auto& e = pkg.exports.front();
    e.raw_tail = encode_fstring_bytes("A.Out");
    const auto second = encode_fstring_bytes("B.输入😀");
    e.raw_tail.insert(e.raw_tail.end(), second.begin(), second.end());
    SpecialExport view;
    std::string error;
    check(read_special_export(pkg, e, e.raw_tail, view, error) && view.complete &&
          view.bytes_consumed == e.raw_tail.size() && view.fields.get("TargetPinPath")->s == "B.输入😀", "pin decoding");
    for (std::size_t i = 0; i < e.raw_tail.size(); ++i)
        check(!read_special_export(pkg, e, std::span(e.raw_tail).first(i), view, error), "truncated link accepted");
    Bytes edited;
    check(rewrite_rigvm_link(pkg, e, "Node.New", "B.输入😀", edited, error) &&
          read_special_export(pkg, e, edited, view, error) && view.fields.get("SourcePinPath")->s == "Node.New" &&
          view.fields.get("TargetPinPath")->s == "B.输入😀", "pin rewrite");
    const Bytes saved = edited;
    check(!rewrite_rigvm_link(pkg, e, "\xff", "B", edited, error) && edited == saved, "invalid UTF-8 accepted");
    e.raw_tail.push_back(0);
    check(!read_special_export(pkg, e, e.raw_tail, view, error) &&
          !rewrite_rigvm_link(pkg, e, "A", "B", edited, error) && edited == saved, "unknown suffix lost");
    pkg.imports[0].object_name = "/Script/Other";
    check(!read_special_export(pkg, e, saved, view, error), "short class match");
}

void native() {
    for (std::size_t i = 6; i < classes.size(); ++i) {
        auto pkg = fixture(classes[i]);
        auto& e = pkg.exports.front();
        TaggedPropertyBlock block;
        SpecialExport view;
        std::string error;
        std::span<const u8> tail;
        check(!read_export_properties(pkg, e, Bytes(13), block, tail, error), "native misclassified as empty tags");
        if (i == 6) continue;
        auto version = [&](std::string key, i32 n) { pkg.summary.custom_versions.push_back({key, n, {}}); };
        if (i == 7) {
            version("DC49959B53C04DE79156EA885E7C5D39", 1);
            e.raw_tail.resize(16);
            e.raw_tail[0] = 42;
        } else if (i == 8) {
            version("A7820CFB20A743598C542C149623CF50", 31);
            e.raw_tail.resize(24);
            e.raw_tail[0] = e.raw_tail[4] = 1;
            e.raw_tail[12] = 2;
        } else if (i == 9) {
            version("9513202EEBA1B279F17FE5BAAB90C3F2", 5);
            e.raw_tail.resize(44);
        } else if (i == 10) {
            version("12345678123456781234567812345678", 5);
            e.raw_tail.resize(88);
        } else {
            e.raw_tail.resize(24);
        }
        check(read_special_export(pkg, e, e.raw_tail, view, error) && view.complete == (i >= 9), classes[i]);
        check(view.bytes_consumed + (i < 9 ? 4 : 0) == e.raw_tail.size(), "native range");
        e.raw_tail.pop_back();
        check(!read_special_export(pkg, e, e.raw_tail, view, error), "truncated native layout");
    }
}

void audit(std::span<char*> roots) {
    namespace fs = std::filesystem;
    std::map<std::string, std::size_t> totals;
    std::string error;
    for (auto root : roots) for (const auto& file : fs::recursive_directory_iterator(root)) {
        auto ext = file.path().extension();
        if (ext != ".uasset" && ext != ".umap") continue;
        Bytes bytes(file.file_size());
        std::ifstream in(file.path(), std::ios::binary);
        check(bool(in.read(reinterpret_cast<char*>(bytes.data()), bytes.size())), "asset read failed");
        PackageData pkg;
        if (!read_ue_uasset(bytes, pkg, error)) throw std::runtime_error(error);
        ++totals["packages"];
        for (const auto& e : pkg.exports) {
            if (e.class_index >= 0) continue;
            const auto& cls = pkg.imports.at(~e.class_index);
            if (cls.outer_index >= 0) continue;
            const auto& module = pkg.imports.at(~cls.outer_index).object_name;
            if (!module.starts_with("/Script/")) continue;
            const auto path = module.substr(8) + "." + cls.object_name;
            auto it = std::find(classes.begin(), classes.end(), path);
            if (it == classes.end()) continue;
            TaggedPropertyBlock block;
            std::span<const u8> tail;
            SpecialExport data;
            if (it - classes.begin() < 6) {
                check(read_export_properties(pkg, e, e.raw_tail, block, tail, error), path);
                check(read_special_export(pkg, e, e.raw_tail, data, error) &&
                      data.bytes_consumed + block.bytes_consumed + tail.size() == e.raw_tail.size(), path);
                ++totals[path + " tags"];
            } else {
                check(read_special_export(pkg, e, e.raw_tail, data, error), path);
                ++totals[path + (data.complete ? " complete" : " partial")];
                if (path != classes[6]) continue;
                Bytes edited;
                auto source = data.fields.get("SourcePinPath")->s;
                auto target = data.fields.get("TargetPinPath")->s;
                check(rewrite_rigvm_link(pkg, e, source, target, edited, error) && edited == e.raw_tail, path);
                source += "_Probe";
                check(rewrite_rigvm_link(pkg, e, source, target, edited, error) &&
                      read_special_export(pkg, e, edited, data, error) && data.fields.get("SourcePinPath")->s == source &&
                      data.fields.get("TargetPinPath")->s == target, path);
            }
        }
    }
    for (const auto& [key, count] : totals) std::cout << key << ": " << count << '\n';
}
}

int main(int argc, char** argv) {
    imports();
    links();
    native();
    if (argc > 2 && std::string_view(argv[1]) == "--audit") audit({argv + 2, static_cast<std::size_t>(argc - 2)});
}
