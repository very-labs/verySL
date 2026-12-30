#include "vsl/ext/ue_asset/dirty_manifest.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

namespace {
using namespace vsl::ext::ue_asset;
namespace fs = std::filesystem;

void check(bool ok, std::string_view what) {
    if (!ok) throw std::runtime_error(std::string(what));
}

DirtyManifest fixture() {
    DirtyManifest m;
    for (auto action : {DirtyAction::RescanAssetRegistry, DirtyAction::RecompileBlueprint,
                        DirtyAction::RecompileMaterial, DirtyAction::ResavePackage}) {
        upsert_dirty_entry(m, {"Content/Asset.uasset", action, "edit\n\"field\"", "0aBc"});
    }
    return m;
}

void compatibility() {
    DirtyManifest m;
    std::string error;
    check(parse_dirty_manifest(R"({"entries":[]})", m, error) && m.version == 1, "implicit version 1");
    check(parse_dirty_manifest(R"({"entries":[{"package":"Content/A.uasset","action":"resave_package","reason":"\uD83D\uDE00\\uD800"}],"version":1})", m, error), "UTF-16 JSON escapes");
    check(m.entries.size() == 1 && m.entries.front().reason == "\xf0\x9f\x98\x80\\uD800", "Unicode normalization");
    auto source = fixture();
    upsert_dirty_entry(source, {"Content/Asset.uasset", DirtyAction::RecompileBlueprint, "updated", "bb"});
    const auto text = serialize_dirty_manifest(source);
    check(parse_dirty_manifest(text, m, error) && m.entries.size() == 4 && m.entries[1].reason == "updated" &&
          m.entries[1].saved_hash_hex == "bb" && serialize_dirty_manifest(m) == text, "version 1 roundtrip");
}

void malformed() {
    auto m = fixture();
    const auto before = serialize_dirty_manifest(m);
    auto reject = [&](const std::string& json) {
        std::string error;
        check(!parse_dirty_manifest(json, m, error) && !error.empty() && serialize_dirty_manifest(m) == before, json);
    };
    for (auto version : {"0", "01", "2", "-1", "1.0", "1e0", "4294967297", "18446744073709551615",
                         "18446744073709551617", "null", "true", "\"1\""}) {
        reject(std::string(R"({"entries":[],"version":)") + version + "}");
    }
    for (auto json : {"", "[]", "{}", R"({"entries":null})", R"({"entries":[1]})", R"({"entries":[]}x)",
                      R"({"entries":[],"format":"new"})", R"({"entries":[],"entries":[]})",
                      R"({"version":1,"\u0076ersion":1,"entries":[]})", R"({"entries":[{}]})"}) reject(json);
    const std::string entry = R"({"package":"A","action":"resave_package")";
    for (auto field : {R"("package":"B")", R"("action":"resave_package")", R"("reason":"a","reason":"b")",
                       R"("reason":false)", R"("saved_hash":null)", R"("saved_hash":"xyz")", R"("type":0)",
                       R"("reason":"\uDC00")", R"("reason":"\uD800\u0041")", "\"reason\":\"a\nb\"", "\"reason\":\"\xc0\x80\""}) {
        reject("{\"entries\":[" + entry + "," + field + "}]}");
    }
    reject("{\"entries\":[" + entry + "}," + entry + "}]}");
    reject(R"({"entries":[{"package":"A\u0000B","action":"resave_package"}]})");
    reject(R"({"entries":[{"package":"A","action":"future"}]})");
    reject(R"({"entries":[{"package":"","action":"resave_package"}]})");
}

struct Scratch {
    fs::path dir = fs::temp_directory_path() / ("vsl-dirty-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::path file = dir / "manifest.json";
    Scratch() { check(fs::create_directory(dir), "create scratch directory"); }
    ~Scratch() {
        std::error_code ec;
        fs::remove(file, ec);
        fs::remove(dir, ec);
    }
    std::string contents() const {
        std::ifstream input(file, std::ios::binary);
        return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    }
};

void save_protection() {
    Scratch scratch;
    const auto path = scratch.file.string();
    std::string error;
    auto good = fixture();
    check(save_dirty_manifest(path, {}, error) && save_dirty_manifest(path, good, error), "create and replace");
    const auto original = serialize_dirty_manifest(good);
    check(scratch.contents() == original, "saved contents");
    auto reject = [&](const DirtyManifest& invalid) {
        error.clear();
        check(serialize_dirty_manifest(invalid).empty() && !save_dirty_manifest(path, invalid, error) &&
              !error.empty() && scratch.contents() == original, "invalid save must preserve original");
    };
    auto bad = good;
    bad.version = 2;
    reject(bad);
    bad = good;
    bad.entries.front().action = static_cast<DirtyAction>(255);
    reject(bad);
    bad = good;
    bad.entries.front().package_path.clear();
    reject(bad);
    bad = good;
    bad.entries.push_back(good.entries.front());
    reject(bad);
    for (const std::string damaged : {"{", R"({"entries":[],"version":2})", R"({"entries":[],"unknown":1})"}) {
        std::ofstream(scratch.file, std::ios::binary | std::ios::trunc) << damaged;
        check(!load_dirty_manifest(path, good, error) && serialize_dirty_manifest(good) == original, "load failure preserves output");
        check(!save_dirty_manifest(path, good, error) && scratch.contents() == damaged, "preserve unsupported file");
    }
    check(!save_dirty_manifest(scratch.dir.string(), good, error) && fs::is_directory(scratch.dir), "reject directory");
}
}

int main() {
    try {
        compatibility();
        malformed();
        save_protection();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    return 0;
}
