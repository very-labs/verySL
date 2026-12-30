#pragma once

#include "vsl/ext/ue_asset/apply_plan.hpp"
#include "vsl/ext/ue_asset/package.hpp"

#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::ext::ue_asset {

class CodecRegistry;

struct OfflineOptions {
    PackageReadOptions read;
    std::function<bool(std::string_view path, std::vector<u8>&, std::string&)> read_dependency;
    const CodecRegistry* codecs = nullptr;
};

bool apply_offline(std::span<const u8> source, const ApplyPlan& plan, std::vector<u8>& output,
                   std::string& error, const OfflineOptions& options = {});

}
