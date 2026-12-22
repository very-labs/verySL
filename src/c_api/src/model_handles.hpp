#pragma once
#include "vsl/wire/vslb.hpp"
#include <span>

struct VslModel {
    vsl::Model model;
};

struct VslView {
    vsl::wire::VslbView view;
    std::span<const vsl::u8> bytes;
};
