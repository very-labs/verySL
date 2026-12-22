#include "vsl/ext/ue_asset/package.hpp"

#include <cctype>
#include <cstdlib>
#include <sstream>
#include <string>

namespace vsl::ext::ue_asset {

std::string extract_object_versions_to_vsl(std::string_view header_src,
                                           std::string_view vsl_package_path) {
    std::ostringstream oss;
    oss << "// Auto-generated from UE ObjectVersion.h\n"
        << "package " << vsl_package_path << "\n\n";

    std::istringstream iss{std::string(header_src)};
    std::string line;
    bool in_enum = false;
    i64 next_val = 0;

    auto trim = [](std::string s) {
        size_t a = 0;
        while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
        size_t b = s.size();
        while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
        return s.substr(a, b - a);
    };

    while (std::getline(iss, line)) {
        // Strip // comments
        if (size_t c = line.find("//"); c != std::string::npos) line = line.substr(0, c);
        line = trim(line);
        if (line.empty()) continue;

        if (!in_enum) {
            if (line.find("enum ") != std::string::npos &&
                (line.find("EUnrealEngineObjectUE5Version") != std::string::npos ||
                 line.find("EUnrealEngineObjectUE4Version") != std::string::npos)) {
                in_enum = true;
                next_val = (line.find("UE5") != std::string::npos) ? 1000 : 0;
            }
            continue;
        }
        if (line.find('}') != std::string::npos) {
            in_enum = false;
            continue;
        }
        if (line == "{") continue;
        if (!line.empty() && line.back() == ',') line.pop_back();
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;

        std::string name;
        if (size_t eq = line.find('='); eq != std::string::npos) {
            name = trim(line.substr(0, eq));
            std::string val_str = trim(line.substr(eq + 1));
            char* end = nullptr;
            long long parsed = std::strtoll(val_str.c_str(), &end, 0);
            if (end && static_cast<size_t>(end - val_str.c_str()) == val_str.size()) {
                next_val = static_cast<i64>(parsed);
            } else {
                continue;  // skip alias like AUTOMATIC_VERSION = AUTOMATIC_VERSION_PLUS_ONE - 1
            }
        } else {
            name = line;
        }

        if (name.empty() || !std::isalpha(static_cast<unsigned char>(name[0]))) continue;
        oss << name << " : int32 = " << next_val << "\n";
        ++next_val;
    }

    return oss.str();
}

}  // namespace vsl::ext::ue_asset
