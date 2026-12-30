#pragma once

#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vsl::ext::ue_asset {

class NativeLayoutRegistry {
public:
    bool load_snapshot(const Model&, std::string& error);
    bool load_files(const BootstrapLayers&, std::string& error);
    size_t size() const { return layouts_.size(); }
    u32 byte_size(std::string_view path) const;
    bool decode(std::string_view path, std::span<const u8> bytes, std::string& out_vsl, std::string& error) const;
    bool encode(std::string_view path, std::string_view value_vsl, std::vector<u8>& out, std::string& error) const;
    bool rewrite(std::string_view path, std::span<const u8> original, std::string_view patch_vsl,
                 std::vector<u8>& out, std::string& error) const;
    CodecCustomHook make_hook(std::string_view path) const;

private:
    friend class UeAssetExtension;
    bool load_files(const BootstrapLayers&, BootstrapRegistry& reflection, std::string& error);

    struct Field {
        std::map<std::string, Field> children;
        std::string wire;
        u32 offset = 0;
        bool render(std::span<const u8>, std::string&) const;
        bool store(const Model&, u32, bool partial, std::span<u8>) const;
    };
    struct Layout {
        u32 size = 0;
        bool complete = false;
        Field root;
        bool append(const Model&, u32, std::span<const u8> original, std::vector<u8>&) const;
    };
    bool write_value(std::string_view, std::span<const u8>, std::string_view, std::vector<u8>&, std::string&) const;
    std::unordered_map<std::string, Layout> layouts_;
};

} // namespace vsl::ext::ue_asset
