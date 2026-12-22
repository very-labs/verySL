#pragma once

#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include <map>

namespace vsl::ext::ue_asset {

class NativeLayoutRegistry {
public:
    bool load_snapshot(const Model&, std::string& error);
    bool load_files(const BootstrapLayers&, std::string& error);
    size_t size() const { return layouts_.size(); }
    bool decode(std::string_view path, std::span<const u8> bytes, std::string& out_vsl, std::string& error) const;
    CodecCustomHook make_hook(std::string_view path) const;

private:
    friend class UeAssetExtension;
    bool load_files(const BootstrapLayers&, BootstrapRegistry& reflection, std::string& error);

    struct Field {
        std::map<std::string, Field> children;
        std::string wire;
        u32 offset = 0;
        bool render(std::span<const u8>, std::string&) const;
    };
    struct Layout { u32 size = 0; Field root; };
    std::unordered_map<std::string, Layout> layouts_;
};

} // namespace vsl::ext::ue_asset
