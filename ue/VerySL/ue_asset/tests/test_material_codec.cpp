#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/material_codec.hpp"
#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"

#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

using namespace vsl;
using namespace vsl::ext::ue_asset;

namespace {
using Bytes = std::vector<u8>;
constexpr auto material = "/Script/Engine.Material";
constexpr auto editor = "/Script/Engine.MaterialEditorOnlyData";
constexpr auto instance = "/Script/Engine.MaterialInstanceEditorOnlyData";

void require(bool ok, const std::string& message) {
    if (ok) return;
    std::cerr << message << '\n';
    std::exit(1);
}

struct Fixture {
    CodecRegistry registry;
    PackageData pkg;
    std::string error;

    Fixture() {
        register_material_codecs(registry);
        CodecDirectories dirs;
        dirs.additions = {VSL_UE_EXT_DIR "/profiles/built-in/serialization/codecs"};
        require(registry.load_directories(dirs, error), error);
        registry.set_super_resolver([](auto) { return material; });
        require(!registry.find_for_class("/Script/Test.DerivedMaterial"), "inherited material codec");
        pkg.imports.resize(2);
        pkg.imports[0].object_name = "/Script/Engine";
        pkg.imports[1].outer_index = -1;
        pkg.exports.resize(1);
        pkg.exports.front().class_index = -2;
        pkg.exports.front().raw_tail = {0xff};
        versions(1018, 123, 68, 49);
    }

    void versions(i32 ue5, i32 main, i32 release, i32 rendering) {
        auto& s = pkg.summary;
        s.ue4_version = 522;
        s.ue5_version = ue5;
        s.legacy_file_version = !ue5 ? -7 : ue5 < 1016 ? -8 : -9;
        s.custom_versions.clear();
        auto add = [&](const char* key, i32 value) {
            if (value >= 0) s.custom_versions.push_back({resolve_custom_version_key(key), value, key});
        };
        add("UE5MainStream", main);
        add("UE5ReleaseStream", release);
        add("RenderingObject", rendering);
    }

    CodecVersionContext context() const {
        auto ctx = TailReadResult{}.context(pkg, pkg.exports.front());
        ctx.current_export = nullptr;
        ctx.package = nullptr;
        return ctx;
    }

    void reject(std::string_view target, const Bytes& data) {
        Model m;
        require(!registry.decode_tail(target, data, context(), m, error), "accepted invalid material layout");
    }

    Model check(std::string_view target, size_t size, std::string_view fields) {
        pkg.imports[1].object_name = target.substr(target.rfind('.') + 1);
        Bytes prefixed(20, 0x5a);
        prefixed[0] = 1;
        prefixed[1] = prefixed[2] = prefixed[3] = 0;
        prefixed.resize(20 + size);
        Model m, again;
        auto r = registry.read_export_tail(pkg, pkg.exports.front(), prefixed, &m);
        require(r.status == TailReadResult::Status::Decoded && r.target == target, r.error);
        require(r.asset_fields_vsl.find(fields) != std::string::npos, r.asset_fields_vsl);
        const Bytes data(size);
        Bytes out{91};
        require(registry.encode_tail(target, m, context(), out, error) && out == data, "standalone encoding");
        require(registry.decode_tail(target, out, context(), again, error) && again.structural_equals(m), "reread");
        out.clear();
        require(registry.rewrite_tail(target, data, m, context(), out, error) && out == data, "unchanged rewrite");
        reject(target, Bytes(size - 1));
        reject(target, Bytes(size + 4));
        for (size_t i = 0; i < size; ++i) {
            auto changed = data;
            changed[i] = 1;
            reject(target, changed);
        }
        return m;
    }

    void blocked(std::string_view target, size_t size, const Model& model, std::string from, std::string to) {
        auto source = text::print_model(model);
        const auto p = source.find(from);
        require(p != source.npos, from);
        source.replace(p, from.size(), to);
        auto edited = text::parse_text(source);
        require(!edited.diags.has_errors(), source);
        Bytes out{91};
        require(!registry.encode_tail(target, edited.model, context(), out, error) && out == Bytes{91}, "unsafe encode");
        require(!registry.rewrite_tail(target, Bytes(size), edited.model, context(), out, error) && out == Bytes{91},
                "unsafe rewrite");
    }
};

void resources() {
    Fixture f;
    f.versions(0, -1, -1, 13);
    f.pkg.summary.ue4_version = 511;
    auto count = f.check(material, 4, "{ NumResourcesToSave = 0 }");
    f.blocked(material, 4, count, "= 0", "= -1");
    f.versions(0, 35, -1, 45);
    f.check(material, 4, "{ NumResourcesToSave = 0 }");
    f.versions(0, 36, -1, 45);
    f.check(material, 8, "{ NumResourcesToSave = 0, bLocalSavedCachedExpressionData_DEPRECATED = false }");
    f.versions(1002, 57, 13, 45);
    auto legacy = f.check(material, 8, "bLocalSavedCachedExpressionData_DEPRECATED");
    f.blocked(material, 8, legacy, "false", "true");
    f.versions(1002, 57, 14, 45);
    Bytes out;
    require(!f.registry.encode_tail(material, legacy, f.context(), out, f.error), "cross-version layout");
    f.check(material, 8, "{ bSavedCachedExpressionData = false, NumResourcesToSave = 0 }");
    f.versions(1009, 104, 41, 46);
    f.check(material, 8, "NumResourcesToSave = 0 }");
    f.versions(1009, 104, 41, 47);
    auto modern = f.check(material, 12, "NumResourcesToSave = 0, bForceNaniteUsage = false }");
    f.blocked(material, 12, modern, "false", "true");
    f.blocked(material, 12, modern, "= 0", "= 1");
    f.blocked(material, 12, modern, "bForceNaniteUsage = false", "bForceNaniteUsage = true");
    f.blocked(material, 12, modern, "bForceNaniteUsage", "UnknownFlag");
}

void guards() {
    Fixture f;
    for (auto type : {editor, instance}) {
        auto m = f.check(type, 4, "EditorCache = { bSavedCachedExpressionData = false }");
        f.blocked(type, 4, m, "false", "true");
        f.blocked(type, 4, m, "false", "0");
        f.blocked(type, 4, m, "false", "false, Unknown = 0");
    }
    for (u32 flags : {0x200u, 0x2000u, 0x80000000u}) {
        f.pkg.summary.package_flags = flags;
        f.reject(material, Bytes(12));
        f.reject(editor, Bytes(4));
    }
    f.pkg.summary.package_flags = 0;
    f.pkg.summary.custom_versions.push_back(f.pkg.summary.custom_versions.front());
    f.reject(material, Bytes(12));
    f.versions(1019, 123, 68, 49);
    f.reject(editor, Bytes(4));
    f.versions(1018, 124, 68, 49);
    f.reject(material, Bytes(12));
    f.versions(1018, 123, 69, 49);
    f.reject(material, Bytes(12));
    f.versions(1018, 123, 68, 50);
    f.reject(material, Bytes(12));
    f.versions(1018, 123, -1, 49);
    f.reject(material, Bytes(12));
    f.versions(1018, 123, 68, -1);
    f.reject(material, Bytes(8));
    f.versions(0, -1, -1, 45);
    f.reject(instance, Bytes(4));
    f.pkg.summary.ue4_version = 510;
    f.reject(material, Bytes(4));
}
}  // namespace

int main() {
    resources();
    guards();
}
