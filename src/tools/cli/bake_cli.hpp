#pragma once
#include <vsl/bake/project.hpp>
#include <charconv>
#include <iostream>
#include <stdexcept>

inline int bake_cli(int argc, char** argv) {
    vsl::bake::ShippingBakePlan plan;
    for (int i = 2; i < argc; ++i) {
        std::string key = argv[i];
        if (key == "--full") { plan.incremental = false; continue; }
        if (key == "--no-pack") { plan.pack = false; continue; }
        if (key == "--keep-provenance") { plan.strip.provenance = false; continue; }
        if (++i == argc) throw std::runtime_error("missing value for " + key);
        std::string value = argv[i];
        if (key == "--workspace") plan.workspace = value;
        else if (key == "--out") plan.output = value;
        else if (key == "--profile") plan.profiles.push_back(value);
        else if (key == "--strip-mount") plan.strip.editor_mounts.push_back(value);
        else if (key == "--target") plan.target = value;
        else if (key == "--jobs") {
            auto end = value.data() + value.size();
            auto [ptr, ec] = std::from_chars(value.data(), end, plan.jobs);
            if (ec != std::errc{} || ptr != end || !plan.jobs || plan.jobs > 1024)
                throw std::runtime_error("invalid --jobs");
        } else if (key == "--variant" || key == "--layer") {
            auto p = value.find('=');
            if (!p || p == std::string::npos || p + 1 == value.size())
                throw std::runtime_error("expected KEY=VALUE for " + key);
            if (key == "--layer") plan.layers[value.substr(0,p)].push_back(value.substr(p+1));
            else plan.variants[value.substr(0,p)] = value.substr(p+1);
        } else throw std::runtime_error("unknown bake option: " + key);
    }
    const auto result = vsl::bake::bake_project(plan);
    std::cout << "built=" << result.built << " reused=" << result.reused << '\n';
    return 0;
}
