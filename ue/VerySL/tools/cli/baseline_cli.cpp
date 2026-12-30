#include "baseline_cli.hpp"
#include "vsl/ext/ue_asset/baseline.hpp"

#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>

int run_baseline_cli(int argc, char** argv) {
    using namespace vsl::ext::ue_asset;
    const auto usage = [] {
        std::cerr << "usage: vsl-ue archive <asset> --store <dir> --out <manifest.vsl>\n"
                     "       vsl-ue restore <manifest.vsl> --store <dir> --out <asset>\n";
        return 2;
    };
    if (argc != 7) return usage();
    const std::string_view command(argv[1]);
    if (command != "archive" && command != "restore") return usage();
    std::filesystem::path store, output;
    for (int i = 3; i < argc; i += 2) {
        const std::string_view flag(argv[i]);
        if (!*argv[i + 1] || std::string_view(argv[i + 1]).starts_with("--")) return usage();
        if (flag == "--store" && store.empty()) store = argv[i + 1];
        else if (flag == "--out" && output.empty()) output = argv[i + 1];
        else return usage();
    }
    std::string error;
    const auto run = command == "archive" ? archive_baseline : restore_baseline;
    if (!run(argv[2], store, output, error)) {
        std::cerr << "error: " << error << '\n';
        return 1;
    }
    std::cout << command << ": loose-files-only; external payloads not fetched\n";
    return 0;
}
