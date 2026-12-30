#pragma once

#include "vsl/ext/ue_asset/package.hpp"

#include <map>
#include <span>
#include <string>
#include <string_view>

namespace vsl::ext::ue_asset::detail::asset {

struct Imports {
    void include(const PackageData&);
    void include(const Model&);
    void shorten(Model&, const BootstrapRegistry* = nullptr, const Model* original = nullptr);
    static void qualify(Model&, std::span<const Model* const> documents = {});

private:
    std::map<std::string, std::string> owners;
    void add(std::string_view name, std::string_view package);
    void package(std::string_view path);
};

}
