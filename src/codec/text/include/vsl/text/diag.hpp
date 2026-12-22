#pragma once

#include "vsl/model/arena.hpp"

#include <string>
#include <vector>

namespace vsl::text {

enum class Severity : u8 {
    Error = 0,
    Warning = 1,
};

struct Diag {
    std::string code;
    std::string message;
    u32 line = 1;
    u32 col = 1;
    Severity severity = Severity::Error;
};

struct Diags {
    std::vector<Diag> items;

    void error(std::string code, std::string msg, u32 line = 1, u32 col = 1) {
        items.push_back(Diag{std::move(code), std::move(msg), line, col, Severity::Error});
    }

    bool has_errors() const {
        for (const auto& d : items) {
            if (d.severity == Severity::Error) return true;
        }
        return false;
    }
};

}  // namespace vsl::text
