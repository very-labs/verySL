#include "baseline_cli.hpp"
#include "property_cli.hpp"
#include "resolved_cli.hpp"
#include "vsl/ext/detail_schema/detail_projector.hpp"
#include "vsl/ext/ue_asset/apply_plan.hpp"
#include "vsl/ext/ue_asset/atomic_write.hpp"
#include "vsl/ext/ue_asset/baseline.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/event_graph.hpp"
#include "vsl/ext/ue_asset/offline_apply.hpp"
#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/ext/ue_asset/package_edit.hpp"
#include "vsl/ext/ue_asset/payload_index.hpp"
#include "vsl/ext/ue_asset/table_codec.hpp"
#include "vsl/ext/ue_asset/ue_extension.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"
#include "vsl/json/json.hpp"
#include "vsl/model/diff.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/model/validate.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"
#include "vsl/wire/vslb.hpp"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

int run_graph_cli(int argc, char** argv);

namespace {

bool read_bytes(const std::string& path, std::vector<vsl::u8>& out) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return false;
    out.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
    return true;
}

bool write_bytes(const std::string& path, const std::vector<vsl::u8>& data,
                 const vsl::ext::ue_asset::AtomicWriteOptions& opts = {}) {
    std::string err;
    if (!vsl::ext::ue_asset::atomic_write_file(path, data, err, opts)) {
        std::cerr << "error: " << err << "\n";
        return false;
    }
    return true;
}

bool load_model_file(const std::string& path, vsl::Model& out) {
    std::vector<vsl::u8> bytes;
    if (!read_bytes(path, bytes)) return false;
    if (vsl::wire::is_vslb(bytes)) {
        out = vsl::wire::decode(bytes, {.max_nodes = vsl::ValidateLimits::offline_max_nodes});
        return true;
    }
    auto parsed = vsl::text::parse_text(
        std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    if (parsed.diags.has_errors()) {
        for (const auto& d : parsed.diags.items) {
            std::cerr << d.code << " (" << d.line << ":" << d.col << "): " << d.message << "\n";
        }
        return false;
    }
    out = std::move(parsed.model);
    return true;
}

std::string resolve_export_class(const vsl::ext::ue_asset::PackageData& pkg,
                                 const vsl::ext::ue_asset::ExportEntry& exp) {
    if (exp.class_index < 0) {
        size_t ii = static_cast<size_t>(-(exp.class_index + 1));
        if (ii < pkg.imports.size()) return pkg.imports[ii].object_name;
    } else if (exp.class_index > 0) {
        size_t ei = static_cast<size_t>(exp.class_index - 1);
        if (ei < pkg.exports.size()) return pkg.exports[ei].object_name;
    }
    return "UObject";
}

void print_usage() {
    std::cerr << "Usage:\n"
              << "  vsl-ue archive <asset> --store <dir> --out <manifest.vsl>\n"
              << "  vsl-ue restore <manifest.vsl> --store <dir> --out <asset>\n"
              << "  vsl-ue plan <steps.vsl|steps.vslb> (--new | --base <file.uasset> | --manifest <base.vsl> --store <dir>) --out <plan.json>\n"
              << "  vsl-ue apply-offline <steps.vsl|steps.vslb> (--base <file.uasset> | --manifest <base.vsl> --store <dir>) --out <new.uasset> [--bootstrap <snapshot>] [--mount /Game=Content ...] [--codecs <dir>] [--fork-codecs <dir>] [--override-codecs <dir>]\n"
              << "  Offline writes (apply-offline, patch-prop, add-prop, rm-prop, rebuild, patch): [--relocate-verified-bulk]\n"
              << "  vsl-ue bp uses <package> --mount /Root=Content ... [--bootstrap <snapshot>]\n"
              << "  vsl-ue bp chain <class> <function> [--reverse] --mount /Root=Content ... [--bootstrap <snapshot>]\n"
              << "  vsl-ue bp origins <package> <node-index> <input> --mount /Root=Content ...\n"
              << "  vsl-ue bp reaching <package> <read-index> --mount /Root=Content ... [--bootstrap <snapshot>]\n"
              << "  vsl-ue bp effects <package> <entry-index> --mount /Root=Content ...\n"
              << "  vsl-ue bp impact <package> <write-index> [--entry <package> <entry-index>] --mount /Root=Content ...\n"
              << "  vsl-ue bp influence <package> <variable-index> [--entry <package> <entry-index>] --mount /Root=Content ...\n"
              << "  vsl-ue bp callers|reads|writes <class> <member> --mount /Root=Content ... [--bootstrap <snapshot>]\n"
              << "  vsl-ue bp exec|data <package> <node-index> [--to <node-index>] [--reverse] --mount /Root=Content ...\n"
              << "  vsl-ue deps <package-or-object> --mount /Root=Content ... [--reverse] [--closure|--cycles|--is-a <base>] [--bootstrap <snapshot>]\n"
              << "  vsl-ue graph <in.uasset> [--mount /Root=Content ...] [--functions] [--bootstrap <snapshot>] [--nodes <dir>] [--out <out.vsl>]\n"
              << "  vsl-ue defaults <snapshot> <type-path> <field> [--index N] [--subobject <name>]\n"
              << "  vsl-ue bootstrap <snapshot-or-directory> [--module <name>] [--nodes <dir>] [--templates]\n"
              << "  vsl-ue bootstrap <snapshot-or-directory> --pins <class-path> [--nodes <dir>]\n"
              << "    [--outputs N | --inputs N | --arg NAME ... | --function OWNER:NAME | --variable OWNER:NAME | --macro BLUEPRINT:GRAPH]\n"
              << "  Bootstrap layers: [--fork-bootstrap <path>] [--override-bootstrap <path>]\n"
              << "  vsl-ue extract-versions <ObjectVersion.h> [--pkg </ue/versions/ue584>] [--out <file.vsl>]\n"
              << "  vsl-ue export <in.uasset> [--pkg </Game/Asset>] [--view asset|resolved|package|fields|raw|enum|diagnostic] [--mount /Root=Content ...] [--bootstrap <snapshot>] [--codecs <dir>] [--fork-codecs <dir>] [--override-codecs <dir>] [--out <out.vsl|out.vslb>]\n"
              << "  vsl-ue scan <dir> [--bootstrap <snapshot>] [--codecs <dir>] [--fork-codecs <dir>] [--override-codecs <dir>]... [--limit N] [--ue4-ver V] [--ue5-ver V]\n"
              << "  vsl-ue inspect <in.uasset> [--export <idx|name>] [--bootstrap <snapshot>] [--detail <detail.vsl>] [--view <name>] [--out <out.json>]\n"
              << "  vsl-ue patch-prop <in.uasset|.umap> --export <idx|name> --prop <Name> [--array-index N] [--ordinal N] [--allow-container-changes] --type <bool|i8|i16|i32|i64|u8|u16|u32|u64|f32|f64|str|name|enum|obj|vsl|layout> --value <Val> [--bootstrap <snapshot>] --out <out.uasset|.umap> [--mark-dirty] [--dirty-manifest <path>] [--history-dir <dir> [--history-keep N]]\n"
              << "  vsl-ue add-prop <in.uasset|.umap> --export <idx|name> --prop <Name> --type <bool|i32|u32|f32|f64|str|name|enum|obj> --value <Val> [--array-index N] --bootstrap <snapshot> [--class <ClassPath>] --out <out.uasset|.umap> [--mark-dirty] [--dirty-manifest <path>] [--history-dir <dir> [--history-keep N]]\n"
              << "  vsl-ue rm-prop <in.uasset|.umap> --export <idx|name> --prop <Name> [--array-index N] [--bootstrap <snapshot>] --out <out.uasset|.umap> [--mark-dirty] [--dirty-manifest <path>] [--history-dir <dir> [--history-keep N]]\n"
              << "  vsl-ue payload <in.uasset|.umap> [--json|--emit-ref [--verbose]] [--get <idx|id-prefix> --out <file> [--raw] [--oodle <lib>]] [--replace <idx|id-prefix> --from <file> --out <out.uasset|.umap> [--history-dir <dir> [--history-keep N]]]\n"
              << "  vsl-ue rebuild <in.vsl|in.vslb> --base <orig.uasset> --out <out.uasset> [--pkg <path>] [--bootstrap <snapshot>] [--history-dir <dir> [--history-keep N]]\n"
              << "  vsl-ue patch <orig.uasset> <delta.vsld> [--view asset|fields|raw] --out <patched.uasset> [--pkg <path>] [--bootstrap <snapshot>] [--history-dir <dir> [--history-keep N]]\n";
}

}  // namespace


namespace {

/// Separate decoded structure from hex passthrough when measuring coverage.
struct EncodeSplit {
    vsl::u64 hex_chars = 0;      // characters inside hex-valued fields
    vsl::u64 structured_chars = 0;  // everything else
    vsl::u32 hex_fields = 0;

    vsl::u64 total() const { return hex_chars + structured_chars; }
    double hex_pct() const {
        const vsl::u64 t = total();
        return t == 0 ? 0.0 : 100.0 * static_cast<double>(hex_chars) / static_cast<double>(t);
    }
};

bool is_hex_field_name(std::string_view n) {
    return n == "TailHex" || n == "ObjectTailHex" || n == "RawHex";
}

void walk_encode_split(const vsl::Model& m, vsl::u32 eid, EncodeSplit& out, vsl::u32 depth = 0) {
    if (depth >= 256 || eid == vsl::kNullId || eid >= m.entries.size()) return;
    const auto& e = m.entries[eid];
    std::string name;
    if (e.head != vsl::kNullId) name = m.format_ref(e.head);

    // Value of this entry, if any.
    vsl::u32 vid = vsl::kNullId;
    if (e.tail != vsl::kNullId && e.tail < m.tails.size()) {
        const auto& t = m.tails[e.tail];
        if (t.kind == vsl::TailKind::Bind || t.kind == vsl::TailKind::Bare ||
            t.kind == vsl::TailKind::In) {
            vid = t.a;
        } else if (t.kind == vsl::TailKind::Typed && t.b != vsl::kNullId &&
                   t.b < m.tails.size()) {
            const auto& init = m.tails[t.b];
            if (init.kind == vsl::TailKind::Bind || init.kind == vsl::TailKind::Bare) {
                vid = init.a;
            }
        }
    }
    if (vid != vsl::kNullId && vid < m.values.size()) {
        const auto& v = m.values[vid];
        const vsl::u64 len = v.kind == vsl::ValueKind::String
                            ? m.str(static_cast<vsl::u32>(v.payload)).size()
                            : 0;
        if (is_hex_field_name(name)) {
            out.hex_chars += len;
            ++out.hex_fields;
        } else {
            out.structured_chars += len;
        }
    }

    // Nested blocks can be bodies or container values behind typed tails.
    vsl::u32 cid = vsl::kNullId;
    if (e.tail != vsl::kNullId && e.tail < m.tails.size()) {
        const auto& t = m.tails[e.tail];
        if (t.kind == vsl::TailKind::Body) {
            cid = t.a;
        } else if (t.kind == vsl::TailKind::Typed && t.b != vsl::kNullId &&
                   t.b < m.tails.size()) {
            const auto& init = m.tails[t.b];
            if (init.kind == vsl::TailKind::Body) cid = init.a;
            else if (init.kind == vsl::TailKind::Bare && init.a != vsl::kNullId &&
                     init.a < m.values.size() &&
                     m.values[init.a].kind == vsl::ValueKind::Container) {
                cid = static_cast<vsl::u32>(m.values[init.a].payload);
            }
        } else if (t.kind == vsl::TailKind::Bare && t.a != vsl::kNullId &&
                   t.a < m.values.size() &&
                   m.values[t.a].kind == vsl::ValueKind::Container) {
            cid = static_cast<vsl::u32>(m.values[t.a].payload);
        }
    }
    if (cid != vsl::kNullId && cid < m.containers.size()) {
        const auto& c = m.containers[cid];
        for (vsl::u32 i = 0; i < c.entries_cnt; ++i) {
            walk_encode_split(m, m.chld[c.entries_off + i], out, depth + 1);
        }
    }
}

}  // namespace

static bool standalone_asset(const std::filesystem::path& path, bool create) {
    namespace fs = std::filesystem;
    if (path.extension() != ".uasset" || fs::is_symlink(path) || (create ? fs::exists(path) : !fs::is_regular_file(path))) return false;
    const auto dir = path.has_parent_path() ? path.parent_path() : fs::path(".");
    if (!fs::exists(dir)) return create;
    const auto fold = [](std::string text) {
        for (auto& c : text) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        return text;
    };
    const auto stem = fold(path.stem().string());
    for (const auto& peer : fs::directory_iterator(dir)) {
        const auto name = peer.path().filename();
        if (!create && name == path.filename()) continue;
        const auto lower = fold(name.string());
        if (!lower.starts_with(stem)) continue;
        const auto suffix = std::string_view(lower).substr(stem.size());
        for (const auto* other : {".uasset", ".umap", ".uexp", ".ubulk", ".uptnl", ".m.ubulk", ".upayload"})
            if (suffix == other) return false;
    }
    return true;
}

static int compile_plan_cli(int argc, char** argv) {
    namespace fs = std::filesystem;
    using namespace vsl::ext::ue_asset;
    const bool offline = std::string_view(argv[1]) == "apply-offline";
    std::string base, dest, manifest, store;
    BootstrapLayers bootstrap;
    CodecDirectories dirs;
    OfflineOptions options;
    std::map<std::string, fs::path, std::less<>> mounts;
    bool create = false;
    for (int i = 3; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg != "--new" && arg != "--relocate-verified-bulk" &&
            (i + 1 == argc || !*argv[i + 1] || std::string_view(argv[i + 1]).starts_with("--"))) {
            std::cerr << "missing value for " << arg << '\n'; return 2;
        }
        if (!offline && arg == "--new" && !create) create = true;
        else if (arg == "--base" && base.empty()) base = argv[++i];
        else if (arg == "--manifest" && manifest.empty()) manifest = argv[++i];
        else if (arg == "--store" && store.empty()) store = argv[++i];
        else if (arg == "--out" && dest.empty()) dest = argv[++i];
        else if (offline && arg == "--relocate-verified-bulk" && !options.read.relocate_verified_bulk) options.read.relocate_verified_bulk = true;
        else if (offline && arg == "--codecs") dirs.additions.emplace_back(argv[++i]);
        else if (offline && arg == "--fork-codecs") dirs.fork_overrides.emplace_back(argv[++i]);
        else if (offline && arg == "--override-codecs") dirs.project_overrides.emplace_back(argv[++i]);
        else if (offline && arg == "--bootstrap") bootstrap.engine.emplace_back(argv[++i]);
        else if (offline && arg == "--mount") {
            const std::string mount = argv[++i];
            const auto eq = mount.find('=');
            const auto root = mount.substr(0, eq);
            if (eq == mount.npos || (root != "/Game" && root != "/Engine") || !fs::is_directory(mount.substr(eq + 1)) ||
                !mounts.emplace(root, fs::canonical(mount.substr(eq + 1))).second) {
                std::cerr << "expected one --mount /Game=<Content> or /Engine=<Content> per root\n"; return 2;
            }
        }
        else { std::cerr << "invalid plan argument: " << arg << '\n'; return 2; }
    }
    if (int(create) + int(!base.empty()) + int(!manifest.empty()) != 1 || manifest.empty() != store.empty() ||
        (!base.empty() && !standalone_asset(base, false)) || dest.empty()) {
        std::cerr << "expected --base <standalone.uasset> or --manifest <base.vsl> --store <dir> (or --new for plan), and --out\n"; return 2;
    }
    if (!store.empty()) {
        const auto rel = fs::weakly_canonical(fs::absolute(dest)).lexically_relative(fs::weakly_canonical(fs::absolute(store)));
        if (!rel.empty() && *rel.begin() != "..") { std::cerr << "output cannot be inside the baseline store\n"; return 2; }
    }
    if (offline && !standalone_asset(dest, true)) {
        std::cerr << "apply-offline requires a new standalone .uasset output\n"; return 2;
    }
    if (!offline && (fs::path(dest).extension() != ".json" || fs::is_symlink(dest) ||
        (fs::exists(dest) && (!fs::is_regular_file(dest) || fs::hard_link_count(dest) != 1 || fs::equivalent(argv[2], dest) ||
         (!base.empty() && fs::equivalent(base, dest)) || (!manifest.empty() && fs::equivalent(manifest, dest)))))) {
        std::cerr << "plan requires a distinct --out <plan.json>\n"; return 2;
    }
    vsl::Model m;
    std::vector<vsl::u8> bytes;
    if (!load_model_file(argv[2], m) || (!base.empty() && !read_bytes(base, bytes))) {
        std::cerr << "cannot read plan input or baseline\n"; return 1;
    }
    vsl::ext::ue_asset::ApplyPlan plan;
    std::string error;
    if (!manifest.empty() && !read_baseline_asset(manifest, store, bytes, error)) { std::cerr << error << '\n'; return 1; }
    if (!compile_apply_plan(m, bytes, create, plan, error)) { std::cerr << error << '\n'; return 1; }
    if (offline) {
        UeAssetExtension extension(VSL_UE_PROFILES);
        if (!bootstrap.engine.empty()) {
            if (!extension.load_files(bootstrap, error)) { std::cerr << error << '\n'; return 1; }
            options.read.reflection = std::make_shared<const BootstrapRegistry>(extension.reflection());
        }
        if (!dirs.additions.empty() || !dirs.fork_overrides.empty() || !dirs.project_overrides.empty() ||
            std::ranges::any_of(plan.steps, [](const auto& step) {
                return step.kind == "NativeSet" || step.kind == "StringEntry" || step.kind == "RemoveString";
            })) {
            if (dirs.additions.empty()) dirs.additions.emplace_back(VSL_UE_PROFILES "/built-in/serialization/codecs");
            auto& codecs = extension.codecs();
            if (bootstrap.engine.empty()) {
                register_graph_pin_codec(codecs);
                register_table_codecs(codecs);
            }
            if (!codecs.load_directories(dirs, error)) { std::cerr << error << '\n'; return 1; }
            options.codecs = &codecs;
        }
        if (!mounts.empty()) options.read_dependency = [&](std::string_view path, std::vector<vsl::u8>& data, std::string& reason) {
            const auto dot = path.rfind('.'), slash = path.find('/', 1);
            const auto it = mounts.find(path.substr(0, slash));
            if (it == mounts.end() || slash == path.npos || dot == path.npos || dot <= slash + 1 ||
                path.find("//") != path.npos || path.substr(0, dot).find_first_not_of("/ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") != path.npos) {
                reason = "unmounted or invalid dependency: " + std::string(path); return false;
            }
            const auto file = it->second / (std::string(path.substr(slash + 1, dot - slash - 1)) + ".uasset");
            if (!standalone_asset(file, false) || file != fs::canonical(file) || !read_bytes(file.string(), data)) {
                reason = "missing or unsafe dependency: " + std::string(path); return false;
            }
            return true;
        };
        std::vector<vsl::u8> output;
        if (!apply_offline(bytes, plan, output, error, options)) { std::cerr << "apply-offline: " << error << '\n'; return 1; }
        if (!standalone_asset(dest, true) || !write_bytes(dest, output)) return 1;
        std::cout << "offline: " << plan.package << " steps=" << plan.steps.size() << " changed=" << (output != bytes)
                  << " blake3=" << package_blake3(output) << '\n';
        if (plan.asset_class.ends_with("Blueprint")) std::cout << "Recompile the Blueprint in UE before use; generated bytecode is not rebuilt.\n";
        if (plan.asset_class.starts_with("/Script/Engine.Material")) std::cout << "Refresh derived material data in UE; shaders are not compiled.\n";
        if (plan.asset_class == "/Script/Engine.StringTable") std::cout << "Refresh localization data in UE before gathering text.\n";
        if (!mounts.empty()) std::cout << "Import updates preserve previous hard dependencies.\n";
        return 0;
    }
    if (std::ranges::any_of(plan.steps, [](const auto& step) { return step.kind == "NativeSet"; })) {
        std::cerr << "NativeSet is available only in apply-offline\n"; return 2;
    }
    const auto text = editor_plan_json(plan);
    return write_bytes(dest, {text.begin(), text.end()}) ? 0 : 1;
}

int run_deps_cli(int argc, char** argv);
int run_bp_cli(int argc, char** argv);

static int run_cli(int argc, char** argv) {
    if (argc < 3) {
        print_usage();
        return 2;
    }
    std::string cmd = argv[1];
    if (cmd == "archive" || cmd == "restore") return run_baseline_cli(argc, argv);
    if (cmd == "plan" || cmd == "apply-offline") return compile_plan_cli(argc, argv);
    if (cmd == "deps") return run_deps_cli(argc, argv);
    if (cmd == "bp") return run_bp_cli(argc, argv);
    if (cmd == "graph" || cmd == "defaults" || cmd == "bootstrap") return run_graph_cli(argc, argv);
    std::vector<std::string> pos;
    std::string out_path;
    std::string base_path;
    std::string pkg_path;
    vsl::ext::ue_asset::CodecDirectories codec_dirs;
    vsl::ext::ue_asset::BootstrapLayers bootstrap_files;
    std::string detail_path;
    const bool selects_model = cmd == "export" || cmd == "patch";
    std::string view_name = selects_model ? "asset" : "default";
    std::string export_sel;
    std::string prop_name;
    std::string prop_type;
    std::string prop_val;
    std::string dirty_manifest_path;
    std::string history_dir;
    std::string bootstrap_class;
    std::string payload_get;
    std::string payload_replace;
    std::string payload_from;
    std::string oodle_lib;
    size_t history_keep = 0;
    vsl::ext::ue_asset::i32 prop_array_index = -1;
    size_t prop_ordinal = std::string_view::npos;
    bool allow_container_changes = false;
    bool has_prop_val = false;
    const bool model_command = selects_model || cmd == "scan" || cmd == "rebuild";
    const bool property_command = cmd == "patch-prop" || cmd == "add-prop" || cmd == "rm-prop";
    const bool bootstrap_command = model_command || property_command || cmd == "inspect";
    bool mark_dirty = false;
    bool payload_raw = false;
    bool payload_json = false;
    bool payload_emit_ref = false;
    bool payload_verbose = false;
    size_t refactor_limit = 0;
    size_t scan_limit = 0;
    vsl::ext::ue_asset::PackageReadOptions read_opts;
    AssetMounts mounts;

    std::unordered_set<std::string> supplied;
    for (int i = 2; i < argc; ++i) {
        std::string a = argv[i];
        if (a.starts_with("--") && a != "--mount" && !a.ends_with("bootstrap") && !a.ends_with("codecs") && !supplied.insert(a).second) {
            std::cerr << "error: duplicate " << a << '\n'; return 2;
        }
        auto need_val = [&](const char* opt) -> const char* {
            if (i + 1 >= argc) {
                std::cerr << "error: missing value for " << opt << "\n";
                return nullptr;
            }
            return argv[++i];
        };
        auto number = [&](auto& value) {
            const auto* v = need_val(a.c_str());
            if (!v) return false;
            const auto result = std::from_chars(v, v + std::strlen(v), value);
            if (result.ec == std::errc{} && !*result.ptr && !std::string_view(v).starts_with('-')) return true;
            std::cerr << "error: invalid " << a << '\n'; return false;
        };
        if (a == "--mount" && cmd == "export") {
            const char* spec = need_val("--mount");
            if (!spec || !add_resolved_mount(mounts, spec)) {
                std::cerr << "error: expected one --mount /Root=Content per root\n"; return 2;
            }
        }
        else if (a == "--out") { const char* v = need_val("--out"); if (!v || !*v) return 2; out_path = v; }
        else if (a == "--base" && cmd == "rebuild") { const char* v = need_val("--base"); if (!v) return 2; base_path = v; }
        else if (a == "--pkg") { const char* v = need_val("--pkg"); if (!v) return 2; pkg_path = v; }
        else if (a == "--codecs") { const char* v = need_val("--codecs"); if (!v) return 2; codec_dirs.additions.emplace_back(v); }
        else if (a == "--bootstrap" && bootstrap_command) { const char* v = need_val("--bootstrap"); if (!v) return 2; bootstrap_files.engine.emplace_back(v); }
        else if (a == "--fork-bootstrap" && bootstrap_command) { const char* v = need_val("--fork-bootstrap"); if (!v) return 2; bootstrap_files.fork_overrides.emplace_back(v); }
        else if (a == "--override-bootstrap" && bootstrap_command) { const char* v = need_val("--override-bootstrap"); if (!v) return 2; bootstrap_files.project_overrides.emplace_back(v); }
        else if (a == "--fork-codecs") { const char* v = need_val("--fork-codecs"); if (!v) return 2; codec_dirs.fork_overrides.emplace_back(v); }
        else if (a == "--override-codecs") { const char* v = need_val("--override-codecs"); if (!v) return 2; codec_dirs.project_overrides.emplace_back(v); }
        else if (a == "--detail") { const char* v = need_val("--detail"); if (!v) return 2; detail_path = v; }
        else if (a == "--view" && (selects_model || cmd == "inspect")) { const char* v = need_val("--view"); if (!v) return 2; view_name = v; }
        else if (a == "--export" && (property_command || cmd == "inspect")) { const char* v = need_val("--export"); if (!v || !*v) return 2; export_sel = v; }
        else if (a == "--prop" && property_command) { const char* v = need_val("--prop"); if (!v) return 2; prop_name = v; }
        else if (a == "--type" && property_command) { const char* v = need_val("--type"); if (!v) return 2; prop_type = v; }
        else if (a == "--value" && property_command) { const char* v = need_val("--value"); if (!v) return 2; prop_val = v; has_prop_val = true; }
        else if (a == "--dirty-manifest" && property_command) { const char* v = need_val("--dirty-manifest"); if (!v || !*v) return 2; dirty_manifest_path = v; }
        else if (a == "--history-dir") { const char* v = need_val("--history-dir"); if (!v || !*v) return 2; history_dir = v; }
        else if (a == "--history-keep") { if (!number(history_keep)) return 2; }
        else if (a == "--array-index" && property_command) { if (!number(prop_array_index)) return 2; }
        else if (a == "--ordinal" && cmd == "patch-prop") {
            if (!number(prop_ordinal) || prop_ordinal == std::string_view::npos) return 2;
        }
        else if (a == "--allow-container-changes" && cmd == "patch-prop") allow_container_changes = true;
        else if (a == "--class" && cmd == "add-prop") { const char* v = need_val("--class"); if (!v) return 2; bootstrap_class = v; }
        else if (a == "--mark-dirty" && property_command) mark_dirty = true;
        else if (a == "--relocate-verified-bulk" && (property_command || cmd == "rebuild" || cmd == "patch"))
            read_opts.relocate_verified_bulk = true;
        else if (a == "--get" && cmd == "payload") { const char* v = need_val("--get"); if (!v || !*v) return 2; payload_get = v; }
        else if (a == "--replace" && cmd == "payload") { const char* v = need_val("--replace"); if (!v || !*v) return 2; payload_replace = v; }
        else if (a == "--from" && cmd == "payload") { const char* v = need_val("--from"); if (!v || !*v) return 2; payload_from = v; }
        else if (a == "--oodle" && cmd == "payload") { const char* v = need_val("--oodle"); if (!v || !*v) return 2; oodle_lib = v; }
        else if (a == "--raw" && cmd == "payload") payload_raw = true;
        else if (a == "--json" && cmd == "payload") payload_json = true;
        else if (a == "--emit-ref" && cmd == "payload") payload_emit_ref = true;
        else if (a == "--verbose" && cmd == "payload") payload_verbose = true;
        else if (a == "--limit") { if (!number(scan_limit)) return 2; }
        else if (a == "--ue4-ver") { if (!number(read_opts.override_ue4_version)) return 2; }
        else if (a == "--ue5-ver") { if (!number(read_opts.override_ue5_version)) return 2; }
        else if (a == "--refactor" && cmd == "corpus") { if (!number(refactor_limit)) return 2; }
        else if (a.starts_with("--")) { std::cerr << "error: unknown option " << a << '\n'; return 2; }
        else pos.push_back(std::move(a));
    }
    const bool resolved = cmd == "export" && view_name == "resolved";
    if (!mounts.empty() && !resolved) { std::cerr << "error: --mount requires --view resolved\n"; return 2; }
    const bool asset_view = view_name == "asset";
    const bool editable = asset_view || view_name == "fields" || view_name == "raw";
    if (selects_model && !editable && !resolved &&
        !(cmd == "export" && (view_name == "package" || view_name == "enum" || view_name == "diagnostic"))) {
        std::cerr << "error: invalid --view for " << cmd << '\n'; return 2;
    }
    using vsl::ext::ue_asset::PackageEditView;
    const auto edit_view = asset_view ? PackageEditView::Asset : view_name == "fields" ? PackageEditView::Fields : PackageEditView::Raw;
    if (supplied.contains("--history-keep") && history_dir.empty()) {
        std::cerr << "error: --history-keep requires --history-dir\n"; return 2;
    }
    if (prop_type == "layout" && bootstrap_files.engine.empty()) {
        std::cerr << "error: --type layout requires --bootstrap\n"; return 2;
    }
    if (cmd == "payload") {
        const bool get = !payload_get.empty(), replace = !payload_replace.empty();
        if ((get && replace) || (replace != !payload_from.empty()) || ((get || replace) != !out_path.empty()) ||
            ((get || replace) && (payload_json || payload_emit_ref)) || (payload_verbose && !payload_emit_ref) ||
            (payload_json && payload_emit_ref) || (payload_raw && !get) || (!oodle_lib.empty() && (!get || payload_raw)) ||
            (!get && !replace && !history_dir.empty())) {
            std::cerr << "error: missing or conflicting payload operations\n"; return 2;
        }
    }
    if (history_keep) {
        namespace fs = std::filesystem;
        const auto history = fs::weakly_canonical(fs::absolute(history_dir));
        const auto in_history = [&](const std::string& source) {
            if (source.empty()) return false;
            const auto parent = fs::weakly_canonical(fs::absolute(source)).parent_path();
            return history == parent || (fs::exists(history) && fs::exists(parent) && fs::equivalent(history, parent));
        };
        if (std::ranges::any_of(pos, in_history) || in_history(base_path) || in_history(payload_from) ||
            in_history(detail_path) || in_history(oodle_lib) || std::ranges::any_of(bootstrap_files.engine, in_history) ||
            std::ranges::any_of(bootstrap_files.fork_overrides, in_history) ||
            std::ranges::any_of(bootstrap_files.project_overrides, in_history)) {
            std::cerr << "error: history pruning requires a directory separate from inputs\n"; return 2;
        }
    }
    for (const auto* path : {&out_path, &dirty_manifest_path}) {
        if (path->empty()) continue;
        namespace fs = std::filesystem;
        const auto target = fs::weakly_canonical(fs::absolute(*path));
        const auto alias = [&](const std::string& source) {
            return !source.empty() && (fs::weakly_canonical(fs::absolute(source)) == target ||
                (fs::exists(source) && fs::exists(target) && fs::equivalent(source, target)));
        };
        if (std::ranges::any_of(pos, alias) || alias(base_path) || alias(payload_from) || alias(detail_path) || alias(oodle_lib) ||
            std::ranges::any_of(bootstrap_files.engine, alias) || std::ranges::any_of(bootstrap_files.fork_overrides, alias) ||
            std::ranges::any_of(bootstrap_files.project_overrides, alias) || (path == &dirty_manifest_path && alias(out_path))) {
            std::cerr << "error: --out must differ from all input paths\n"; return 2;
        }
        if (path == &dirty_manifest_path || cmd == "export" || cmd == "inspect" || cmd == "extract-versions" || (cmd == "payload" && payload_replace.empty())) {
            auto ext = target.extension().string();
            for (auto& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (ext == ".uasset" || ext == ".umap") { std::cerr << "error: refusing non-package output to an asset path\n"; return 2; }
        }
    }

    if (cmd == "extract-versions" && pos.size() == 1) {
        std::vector<vsl::u8> bytes;
        if (!read_bytes(pos[0], bytes)) {
            std::cerr << "error: cannot read " << pos[0] << "\n";
            return 1;
        }
        std::string_view src(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        std::string vsl = vsl::ext::ue_asset::extract_object_versions_to_vsl(
            src, pkg_path.empty() ? "/ue/versions/ue584" : pkg_path);
        if (!out_path.empty()) {
            if (!write_bytes(out_path, {vsl.begin(), vsl.end()})) return 1;
        } else {
            std::cout << vsl;
        }
        return 0;
    }

    vsl::ext::ue_asset::UeAssetExtension extension(VSL_UE_PROFILES);
    auto& codec_reg = extension.codecs();
    const vsl::ext::ue_asset::CodecRegistry* codec_ptr = nullptr;
    if (bootstrap_files.engine.empty() && (!bootstrap_files.fork_overrides.empty() || !bootstrap_files.project_overrides.empty())) {
        std::cerr << "error: bootstrap overrides require --bootstrap\n";
        return 2;
    }
    if (!bootstrap_files.engine.empty()) {
        std::string error;
        if (!extension.load_files(bootstrap_files, error)) { std::cerr << "error: " << error << '\n'; return 1; }
        read_opts.reflection = std::make_shared<const vsl::ext::ue_asset::BootstrapRegistry>(extension.reflection());
    }
    const bool use_codecs = !bootstrap_files.engine.empty() || view_name != "raw";
    if (model_command && use_codecs && codec_dirs.additions.empty())
        codec_dirs.additions.emplace_back(VSL_UE_PROFILES "/built-in/serialization/codecs");
    if (model_command && (!codec_dirs.additions.empty() ||
        !codec_dirs.fork_overrides.empty() || !codec_dirs.project_overrides.empty())) {
        std::string error;
        if (bootstrap_files.engine.empty()) {
            vsl::ext::ue_asset::register_graph_pin_codec(codec_reg);
            vsl::ext::ue_asset::register_table_codecs(codec_reg);
        }
        if (!codec_reg.load_directories(codec_dirs, error)) {
            std::cerr << "error: " << error << "\n";
            return 1;
        }
        codec_ptr = &codec_reg;
    }

    if (cmd == "scan" && pos.size() == 1) {
        namespace fs = std::filesystem;
        std::error_code ec;
        size_t total = 0, pkg_ok = 0, pkg_fail = 0;
        size_t total_exports = 0, prop_ok = 0, total_props = 0, fixed_props = 0;
        size_t opaque_props = 0, opaque_children = 0, reflected_props = 0;
        size_t ue4_pkgs = 0, ue5_pkgs = 0, cv_pkgs = 0;
        std::map<std::string, size_t> err_counts, tail_counts, saved_versions, missing;

        for (auto it = fs::recursive_directory_iterator(pos[0], fs::directory_options::skip_permission_denied, ec);
             !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (!it->is_regular_file(ec)) continue;
            if (it->path().extension() != ".uasset" && it->path().extension() != ".umap") continue;
            if (scan_limit > 0 && total >= scan_limit) break;
            ++total;

            std::vector<vsl::u8> bytes;
            if (!read_bytes(it->path().string(), bytes)) {
                ++pkg_fail;
                ++err_counts["cannot read file"];
                continue;
            }
            vsl::ext::ue_asset::PackageData pkg;
            std::string err;
            if (!vsl::ext::ue_asset::read_ue_uasset(bytes, pkg, err, read_opts)) {
                ++pkg_fail;
                ++err_counts[err];
                continue;
            }
            ++pkg_ok;
            const auto& v = pkg.summary.saved_by;
            ++saved_versions[v.major ? std::to_string(v.major) + "." + std::to_string(v.minor) + "." + std::to_string(v.patch) : "unknown"];
            if (pkg.summary.ue5_version > 0) ++ue5_pkgs;
            else ++ue4_pkgs;
            if (pkg.summary.has_custom_versions()) ++cv_pkgs;

            for (const auto& exp : pkg.exports) {
                ++total_exports;
                if (exp.raw_tail.empty()) { ++tail_counts["empty export"]; continue; }
                std::span<const vsl::u8> tail;
                vsl::ext::ue_asset::TaggedPropertyBlock blk;
                std::string perr;
                if (vsl::ext::ue_asset::read_export_properties(pkg, exp, exp.raw_tail, blk, tail, perr)) {
                    ++prop_ok;
                    if (codec_ptr) {
                        auto r = codec_ptr->read_export_tail(pkg, exp, tail);
                        using Status = vsl::ext::ue_asset::TailReadResult::Status;
                        if (r.status == Status::Unregistered) ++missing[r.target.empty() ? "<unresolved>" : r.target];
                        ++tail_counts[r.status == Status::Empty ? "empty" : r.status == Status::GuidOnly ? "GUID only" :
                            r.status == Status::Unregistered ? "unregistered" :
                            r.target + (r.status == Status::Decoded ? " decoded" : " rejected")];
                    }
                    total_props += blk.props.size();
                    for (const auto& pr : blk.props) {
                        fixed_props += pr.is_in_place_patchable;
                        opaque_props += pr.opaque_value;
                        opaque_children += pr.has_opaque_children;
                        reflected_props += !pr.reflected_type.empty();
                    }
                } else {
                    vsl::ext::ue_asset::SpecialExport special;
                    if (vsl::ext::ue_asset::read_special_export(pkg, exp, exp.raw_tail, special, perr))
                        ++tail_counts[special.complete ? "special layout" : "partially read special layout"];
                    else ++err_counts["unread properties: " + resolve_export_class(pkg, exp)];
                }
            }
        }

        std::cout << "Scan root: " << pos[0] << "\n"
                  << "  Files scanned : " << total << " (parsed: " << pkg_ok << ", failed: " << pkg_fail << ")\n"
                  << "  Versions      : UE4=" << ue4_pkgs << ", UE5=" << ue5_pkgs
                  << ", with CustomVersions=" << cv_pkgs << "\n"
                  << "  Exports       : " << total_exports << " (tagged-props decoded: " << prop_ok
                  << ", total props: " << total_props
                  << ", fixed-width: " << fixed_props << ")\n"
                  << "  Fields        : opaque=" << opaque_props << ", opaque children=" << opaque_children
                  << ", reflected read-only=" << reflected_props << "\n";
        if (ec) { std::cerr << "scan failed: " << ec.message() << "\n"; return 1; }
        for (const auto& [key, n] : saved_versions) std::cout << "  SavedBy " << key << " = " << n << "\n";
        for (const auto& [key, n] : tail_counts) std::cout << "  Tail " << key << " = " << n << "\n";
        std::vector<std::pair<std::string, size_t>> ranked(missing.begin(), missing.end());
        std::stable_sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        for (size_t i = 0; i < ranked.size() && i < 10; ++i)
            std::cout << "  Unregistered " << ranked[i].first << " = " << ranked[i].second << "\n";
        if (!err_counts.empty()) {
            std::cout << "  Error summary :\n";
            for (const auto& [k, v] : err_counts) {
                std::cout << "    " << v << "x " << k << "\n";
            }
        }
        return pkg_fail == 0 ? 0 : 1;
    }

    if (cmd == "inspect" && pos.size() == 1) {
        std::vector<vsl::u8> bytes;
        if (!read_bytes(pos[0], bytes)) {
            std::cerr << "error: cannot read " << pos[0] << "\n";
            return 1;
        }
        vsl::ext::ue_asset::PackageData pkg;
        std::string err;
        if (!vsl::ext::ue_asset::read_package(bytes, pkg, err, read_opts)) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }
        size_t exp_idx = 0;
        if (!vsl::ext::ue_asset::select_export(pkg, export_sel, exp_idx, err)) {
            std::cerr << "error: " << err << '\n'; return 1;
        }
        const auto& exp = pkg.exports[exp_idx];
        const std::string cls_name = resolve_export_class(pkg, exp);

        std::span<const vsl::u8> tail;
        vsl::ext::ue_asset::TaggedPropertyBlock blk;
        std::string perr;
        if (!vsl::ext::ue_asset::read_export_properties(pkg, exp, exp.raw_tail, blk, tail, perr)) {
            vsl::ext::ue_asset::SpecialExport special;
            if (!vsl::ext::ue_asset::read_special_export(pkg, exp, exp.raw_tail, special, err)) {
                std::cerr << "error: " << exp.object_name << ": " << (perr.empty() ? "invalid property block" : perr) << '\n';
                return 1;
            }
            using vsl::json::Value;
            auto result = vsl::json::dump(Value::object({{"class", Value::string(cls_name)}, {"readOnly", Value::boolean(true)},
                {"complete", Value::boolean(special.complete)}, {"bytesConsumed", Value::uinteger(special.bytes_consumed)},
                {"fields", std::move(special.fields)}})) + "\n";
            if (!out_path.empty()) return write_bytes(out_path, {result.begin(), result.end()}) ? 0 : 1;
            std::cout << result;
            return 0;
        }

        auto safe_id = [](std::string_view s) {
            std::string out;
            out.reserve(s.size());
            for (char ch : s) {
                if (std::isalnum(static_cast<unsigned char>(ch)) || ch == '_') out.push_back(ch);
                else out.push_back('_');
            }
            if (out.empty() || std::isdigit(static_cast<unsigned char>(out[0]))) out = "_" + out;
            return out;
        };
        const std::string safe_cls = safe_id(cls_name);
        const std::string safe_obj = safe_id(exp.object_name);
        std::ostringstream schema_oss, inst_oss;
        schema_oss << "package /ue/reflected\n" << safe_cls << " : Class {\n";
        inst_oss << "package /ue/instance\n" << safe_obj << " : " << safe_cls << " {\n";
        const auto keys = blk.projected_keys();
        std::map<std::pair<std::string_view, vsl::ext::ue_asset::i32>, size_t> occurrences;
        for (const auto& pr : blk.props) ++occurrences[{pr.name, pr.array_index}];
        for (size_t k = 0; k < blk.props.size(); ++k) {
            const auto& pr = blk.props[k];
            const auto& safe = keys[k];
            std::string ty = pr.type_nodes.empty() ? "unknown" : pr.type_nodes[0].name;
            if (!pr.is_in_place_patchable || pr.opaque_value || pr.has_opaque_children || !pr.reflected_type.empty() ||
                pr.is_layout_selector() || pr.name.find('.') != pr.name.npos || occurrences.at({pr.name, pr.array_index}) != 1) {
                schema_oss << "    #[Detail{ read_only = true }]\n";
            }
            schema_oss << "    " << safe << " : " << ty << "\n";
            inst_oss << "    " << safe << " = " << pr.vsl_value << "\n";
        }
        schema_oss << "}\n";
        inst_oss << "}\n";

        vsl::ext::detail_schema::DetailRegistry dreg;
        if (!dreg.load_type_schema(schema_oss.str(), err)) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }
        if (!detail_path.empty()) {
            std::vector<vsl::u8> dbytes;
            if (!read_bytes(detail_path, dbytes)) {
                std::cerr << "error: cannot read detail schema " << detail_path << "\n";
                return 1;
            }
            if (!dreg.load_detail_schema(
                    std::string_view(reinterpret_cast<const char*>(dbytes.data()), dbytes.size()), err)) {
                std::cerr << "error: " << err << "\n";
                return 1;
            }
        }
        auto inst_parsed = vsl::text::parse_text(inst_oss.str());
        if (inst_parsed.diags.has_errors()) {
            std::cerr << "error: invalid property projection: " << inst_parsed.diags.items.front().message << '\n'; return 1;
        }
        vsl::ext::detail_schema::ProjectOptions popts;
        popts.view_name = view_name;
        auto tree = dreg.project(safe_cls, &inst_parsed.model, popts);
        std::string json = vsl::ext::detail_schema::detail_tree_to_json(tree);
        if (!out_path.empty()) {
            json += '\n';
            if (!write_bytes(out_path, {json.begin(), json.end()})) return 1;
        } else {
            std::cout << json << "\n";
        }
        return 0;
    }

    if ((cmd == "patch-prop" || cmd == "add-prop" || cmd == "rm-prop") && pos.size() == 1 &&
        !prop_name.empty() && !out_path.empty()) {
        if (cmd == "rm-prop" && (has_prop_val || !prop_type.empty())) {
            std::cerr << "error: rm-prop does not accept --type or --value\n";
            return 2;
        }
        return run_property_cli({cmd, pos[0], out_path, export_sel, prop_name, prop_type, prop_val,
                                 dirty_manifest_path, history_dir, bootstrap_class, history_keep,
                                 prop_array_index, mark_dirty, has_prop_val, prop_ordinal, allow_container_changes}, extension, read_opts);
    }

    if (cmd == "payload" && pos.size() == 1) {
        std::string err;
        const auto locator = [](const std::string& s) {
            return s.size() < 16 && s.find_first_not_of("0123456789") == s.npos ? "#" + s : s;
        };
        if (!payload_replace.empty()) {
            std::vector<vsl::u8> orig_bytes, new_raw, out_bytes;
            if (!read_bytes(pos[0], orig_bytes)) {
                std::cerr << "error: cannot read " << pos[0] << "\n";
                return 1;
            }
            if (!read_bytes(payload_from, new_raw)) {
                std::cerr << "error: cannot read " << payload_from << "\n";
                return 1;
            }
            std::string new_id;
            if (!vsl::ext::ue_asset::replace_trailer_payload(
                    orig_bytes, locator(payload_replace), new_raw, out_bytes, new_id, err, read_opts)) {
                std::cerr << "error: " << err << "\n";
                return 1;
            }
            vsl::ext::ue_asset::AtomicWriteOptions write_opts;
            write_opts.history_dir = history_dir;
            write_opts.max_history_per_asset = history_keep;
            if (!write_bytes(out_path, out_bytes, write_opts)) return 1;
            std::cout << "Replaced payload -> @" << new_id.substr(0, std::min<size_t>(new_id.size(), 16))
                      << " (" << out_bytes.size() << " bytes)\n";
            return 0;
        }
        vsl::ext::ue_asset::AssetPayloadIndex index;
        if (!vsl::ext::ue_asset::build_payload_index_from_file(pos[0], index, err)) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }
        if (!payload_get.empty()) {
            vsl::ext::ue_asset::ResolvedPayload resolved;
            if (!vsl::ext::ue_asset::resolve_payload(index, locator(payload_get), resolved, err)) {
                std::cerr << "error: " << err << "\n";
                return 1;
            }
            vsl::ext::ue_asset::DataRefExtensionRegistry reg;
            if (!payload_raw && !oodle_lib.empty()) {
                if (!reg.load_oodle_library(oodle_lib, err)) {
                    std::cerr << "error: " << err << "\n";
                    return 1;
                }
            }
            std::vector<vsl::u8> data;
            if (!vsl::ext::ue_asset::read_payload_bytes(pos[0], resolved, payload_raw, data, err, &reg)) {
                std::cerr << "error: " << err << "\n";
                return 1;
            }
            if (!payload_raw && !reg.verify_digest(data, "iohash", resolved.id_hex, err)) {
                std::cerr << "error: payload integrity check failed: " << err << "\n";
                return 1;
            }
            vsl::ext::ue_asset::AtomicWriteOptions write_opts;
            write_opts.history_dir = history_dir;
            write_opts.max_history_per_asset = history_keep;
            if (!write_bytes(out_path, data, write_opts)) return 1;
            std::cout << "Extracted " << resolved.id_hex << " (" << data.size() << " bytes)\n";
            return 0;
        }
        using J = vsl::json::Value;
        J entries = J::array();
        std::ostringstream listing;
        for (size_t i = 0; i < index.trailer.payloads.size(); ++i) {
            const auto& rec = index.trailer.payloads[i];
            vsl::ext::ue_asset::ResolvedPayload r{rec.id_hex};
            if (!rec.access_mode && (!vsl::ext::ue_asset::resolve_payload(index, rec.id_hex, r, err) ||
                !vsl::ext::ue_asset::read_payload_header(pos[0], r, err))) {
                std::cerr << "error: payload " << i << ": " << err << '\n'; return 1;
            }
            const auto access = vsl::ext::ue_asset::access_mode_name(rec.access_mode);
            const auto codec = r.header_parsed ? vsl::ext::ue_asset::compression_method_name(r.compression) : "unknown";
            const auto offset = rec.access_mode ? rec.offset_in_file : static_cast<vsl::i64>(r.file_offset);
            if (payload_emit_ref) {
                listing << vsl::ext::ue_asset::format_data_ref(r, payload_verbose && r.header_parsed) << '\n';
            } else if (payload_json) {
                J row = J::object();
                row.set("index", J::uinteger(i));
                row.set("id", J::string(rec.id_hex));
                row.set("access", J::string(std::string(access)));
                row.set("codec", J::string(std::string(codec)));
                row.set("offset", offset < 0 ? J::null() : J::integer(offset));
                row.set("compressedSize", rec.compressed_size < 0 ? J::null() : J::integer(rec.compressed_size));
                row.set("rawSize", J::integer(rec.raw_size));
                entries.a.push_back(std::move(row));
            } else {
                listing << "[" << i << "] " << rec.id_hex << " access=" << access << " codec=" << codec
                        << " offset=" << offset << " comp=" << rec.compressed_size << " raw=" << rec.raw_size << '\n';
            }
        }
        if (payload_json) {
            J result = J::object();
            result.set("file", J::string(pos[0]));
            result.set("savedHash", J::string(index.saved_hash_hex));
            result.set("trailerOffset", J::uinteger(index.trailer.trailer_offset));
            result.set("trailerVersion", J::integer(index.trailer.version));
            result.set("payloads", std::move(entries));
            std::cout << vsl::json::dump(result) << '\n';
        } else std::cout << listing.str();
        return 0;
    }

    if (cmd == "export" && pos.size() == 1) {
        std::vector<vsl::u8> bytes;
        if (!read_bytes(pos[0], bytes)) {
            std::cerr << "error: cannot read " << pos[0] << "\n";
            return 1;
        }
        vsl::ext::ue_asset::PackageData pkg;
        std::string err;
        const auto path = pkg_path.empty() && !asset_view ? "/game/asset" : pkg_path;
        vsl::Model m;
        if (view_name == "enum") {
            if (!codec_ptr || !vsl::ext::ue_asset::read_ue_uasset(bytes, pkg, err, read_opts) ||
                !vsl::ext::ue_asset::export_ue_enum_snapshot(pkg, pkg_path, *codec_ptr, m, err)) {
                std::cerr << "error: " << (err.empty() ? "missing enum codec" : err) << '\n'; return 1;
            }
        } else if (resolved) {
            if (!export_resolved(bytes, pos[0], pkg_path, mounts, read_opts, codec_ptr, m, err)) {
                std::cerr << "error: " << err << '\n'; return 1;
            }
        } else if (editable) {
            vsl::ext::ue_asset::SerializationContext context;
            context.keep_exports = false;
            if (!vsl::ext::ue_asset::export_ue_edit_model(bytes, path, edit_view, m, err, codec_ptr, read_opts, &context)) {
                std::cerr << "error: " << err << '\n'; return 1;
            }
            for (const auto& message : context.diagnostics) std::cerr << "warning: " << message << '\n';
        } else {
            if (!vsl::ext::ue_asset::read_package(bytes, pkg, err, read_opts)) {
                std::cerr << "error: " << err << "\n"; return 1;
            }
            m = view_name == "diagnostic" ? vsl::ext::ue_asset::export_serialization_model(pkg, path, true, codec_ptr)
                                          : vsl::ext::ue_asset::export_package_tables(pkg, path, true, codec_ptr);
        }
        if (!m.package_ref) { std::cerr << "error: package projection failed\n"; return 1; }
        if (!out_path.empty()) {
            if (out_path.size() >= 5 && out_path.substr(out_path.size() - 5) == ".vslb") {
                if (!write_bytes(out_path, vsl::wire::encode(m, true))) return 1;
            } else {
                auto text = vsl::text::print_model(m);
                if (!write_bytes(out_path, {text.begin(), text.end()})) return 1;
            }
        } else {
            std::cout << vsl::text::print_model(m);
        }
        return 0;
    }

    if (((cmd == "rebuild" && pos.size() == 1) || (cmd == "patch" && pos.size() == 2)) && !out_path.empty()) {
        if (cmd == "rebuild" && base_path.empty()) {
            std::cerr << "error: rebuild requires --base pointing to the original UE package\n"; return 2;
        }
        std::vector<vsl::u8> original, output;
        if (!read_bytes(cmd == "rebuild" ? base_path : pos[0], original)) {
            std::cerr << "error: cannot read base package\n"; return 1;
        }
        const auto path = pkg_path.empty() && cmd == "patch" && !asset_view ? "/game/asset" : pkg_path;
        std::string err;
        vsl::Model edited;
        if (cmd == "patch") {
            std::vector<vsl::u8> patch_bytes;
            if (!read_bytes(pos[1], patch_bytes)) { std::cerr << "error: cannot read delta\n"; return 1; }
            vsl::Model base;
            if (!vsl::ext::ue_asset::export_ue_edit_model(original, path, edit_view, base, err, codec_ptr, read_opts)) {
                std::cerr << "error: " << err << '\n'; return 1;
            }
            const auto delta = vsl::wire::decode_patch(patch_bytes);
            if (!delta.base_hash || !delta.target_hash) { std::cerr << "error: unchecked delta\n"; return 1; }
            edited = vsl::apply_patch(base, delta);
        } else if (!load_model_file(pos[0], edited)) {
            std::cerr << "error: invalid or unreadable model\n"; return 1;
        }
        if (!vsl::ext::ue_asset::rewrite_ue_edit_model(original, path, edited, output, err, codec_ptr, read_opts)) {
            std::cerr << "error: " << err << "\n"; return 1;
        }
        vsl::ext::ue_asset::AtomicWriteOptions write_opts;
        write_opts.history_dir = history_dir;
        write_opts.max_history_per_asset = history_keep;
        if (!write_bytes(out_path, output, write_opts)) return 1;
        return 0;
    }


    if (cmd == "corpus" && pos.size() == 1) {
        namespace fs = std::filesystem;
        std::error_code ec;

        size_t scanned = 0, read_fail = 0, empty_model = 0;
        size_t text_ok = 0, text_fail = 0;
        size_t wire_ok = 0, wire_fail = 0;
        size_t refactor_checked = 0, refactor_ok = 0, refactor_fail = 0;
        size_t total_entries = 0, total_containers = 0;
        EncodeSplit split;
        vsl::u64 total_text_bytes = 0, total_vslb_bytes = 0;
        size_t hygiene_ok = 0, hygiene_fail = 0;
        std::map<std::string, size_t> err_counts;
        std::vector<double> read_ms, export_ms, print_ms, parse_ms, encode_ms, decode_ms;

        auto pct = [](std::vector<double> v, double q) {
            if (v.empty()) return 0.0;
            std::sort(v.begin(), v.end());
            const size_t i = static_cast<size_t>(q * static_cast<double>(v.size() - 1));
            return v[i];
        };
        auto ms_since = [](std::chrono::steady_clock::time_point t0) {
            return std::chrono::duration<double, std::milli>(
                       std::chrono::steady_clock::now() - t0).count();
        };

        std::vector<std::string> paths;
        for (auto it = fs::recursive_directory_iterator(pos[0], fs::directory_options::skip_permission_denied, ec);
             !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (!it->is_regular_file(ec)) continue;
            if (it->path().extension() != ".uasset" && it->path().extension() != ".umap") continue;
            paths.push_back(it->path().string());
        }
        std::sort(paths.begin(), paths.end());

        for (const auto& path : paths) {
            if (scan_limit > 0 && scanned >= scan_limit) break;
            ++scanned;

            std::vector<vsl::u8> bytes;
            if (!read_bytes(path, bytes)) {
                ++read_fail;
                ++err_counts["cannot read file"];
                continue;
            }
            auto t0 = std::chrono::steady_clock::now();
            vsl::ext::ue_asset::PackageData pkg;
            std::string err;
            if (!vsl::ext::ue_asset::read_ue_uasset(bytes, pkg, err, read_opts)) {
                ++read_fail;
                ++err_counts[err.empty() ? "read failed" : err];
                continue;
            }
            read_ms.push_back(ms_since(t0));

            t0 = std::chrono::steady_clock::now();
            // Without decoding, all export data counts as hex.
            vsl::Model m = vsl::ext::ue_asset::export_serialization_model(
                pkg, "/corpus/asset", /*decode_properties=*/true);
            export_ms.push_back(ms_since(t0));

            if (m.root_entries.empty()) {
                ++empty_model;
                continue;
            }
            total_entries += m.entries.size();
            total_containers += m.containers.size();
            for (vsl::u32 re : m.root_entries) walk_encode_split(m, re, split);
            const vsl::u64 model_hash = vsl::hash_model(m);

            // 1. Canonical text fixpoint: print -> parse -> same hash.
            t0 = std::chrono::steady_clock::now();
            const std::string text = vsl::text::print_model(m);
            print_ms.push_back(ms_since(t0));
            total_text_bytes += text.size();

            t0 = std::chrono::steady_clock::now();
            auto reparsed = vsl::text::parse_text(text);
            parse_ms.push_back(ms_since(t0));
            if (reparsed.diags.has_errors()) {
                ++text_fail;
                ++err_counts["text reparse errors"];
            } else if (vsl::hash_model(reparsed.model) != model_hash) {
                ++text_fail;
                ++err_counts["text fixpoint hash mismatch"];
                std::cerr << "text-fixpoint FAIL: " << path << "\n";
            } else {
                ++text_ok;
            }

            // 2. VSLB round-trip with hash equality.
            t0 = std::chrono::steady_clock::now();
            const std::vector<vsl::u8> bin = vsl::wire::encode(m, true);
            encode_ms.push_back(ms_since(t0));
            total_vslb_bytes += bin.size();

            t0 = std::chrono::steady_clock::now();
            bool wire_bad = false;
            try {
                const auto back = vsl::wire::decode(bin, {.max_nodes = vsl::ValidateLimits::offline_max_nodes});
                if (vsl::hash_model(back) != model_hash) {
                    wire_bad = true;
                    ++err_counts["wire hash mismatch"];
                }
            } catch (const std::exception& ex) {
                wire_bad = true;
                ++err_counts[std::string("wire decode: ") + ex.what()];
            }
            decode_ms.push_back(ms_since(t0));
            if (wire_bad) ++wire_fail; else ++wire_ok;

            // 2b. Export hygiene gate: zero internal bookkeeping key leaks + print idempotency
            // (reuses `text` and `reparsed.model` from step 1 to avoid redundant print+parse).
            auto hygiene = vsl::ext::ue_asset::check_export_hygiene(m, /*check_idempotency=*/false);
            if (reparsed.diags.has_errors() || vsl::text::print_model(reparsed.model) != text) {
                hygiene.print_idempotent = false;
            }
            if (hygiene.ok()) {
                ++hygiene_ok;
            } else {
                ++hygiene_fail;
                if (hygiene.leaked_key_count > 0) ++err_counts["hygiene: internal bookkeeping key leaked"];
                if (!hygiene.print_idempotent) ++err_counts["hygiene: print not idempotent"];
            }

            // 3. Optional refactor round-trip: perturb, diff, invert, restore.
            if (refactor_limit > 0 && refactor_checked < refactor_limit) {
                ++refactor_checked;
                vsl::Model edited = m;
                // Rename the first named root entry's head: a real structural edit.
                bool renamed = false;
                for (vsl::u32 eid : edited.root_entries) {
                    if (eid == vsl::kNullId || eid >= edited.entries.size()) continue;
                    if (edited.entries[eid].head == vsl::kNullId) continue;
                    vsl::RefRec rr;
                    std::vector<vsl::u32> pids;
                    vsl::PartRec pr;
                    pr.sep = vsl::PartSep::First;
                    pr.name = edited.intern_string("__corpus_renamed__");
                    pr.ordinal = vsl::kNoOrdinal;
                    pids.push_back(edited.add_part(pr));
                    auto [po, pc] = edited.push_chld(pids);
                    rr.parts_off = po;
                    rr.parts_cnt = pc;
                    rr.scope = vsl::RefScope::None;
                    edited.entries[eid].head = edited.add_ref(rr);
                    renamed = true;
                    break;
                }
                if (!renamed) {
                    ++refactor_fail;
                    ++err_counts["refactor: no named root entry"];
                } else {
                    try {
                        const vsl::Patch p = vsl::diff_models(m, edited);
                        const vsl::Model forward = vsl::apply_patch(m, p);
                        const vsl::Patch inv = vsl::invert_patch(m, p);
                        const vsl::Model restored = vsl::apply_patch(forward, inv);
                        if (vsl::hash_model(restored) == model_hash) {
                            ++refactor_ok;
                        } else {
                            ++refactor_fail;
                            ++err_counts["refactor: inverse did not restore"];
                        }
                    } catch (const std::exception& ex) {
                        ++refactor_fail;
                        ++err_counts[std::string("refactor threw: ") + ex.what()];
                    }
                }
            }
        }

        const size_t parsed = scanned - read_fail;
        std::cout << "Corpus root      : " << pos[0] << "\n"
                  << "  Files scanned  : " << scanned << "\n"
                  << "  Package read   : " << parsed << " ok, " << read_fail << " failed\n"
                  << "  Empty models   : " << empty_model << "\n"
                  << "  Text fixpoint  : " << text_ok << " ok, " << text_fail << " failed\n"
                  << "  VSLB roundtrip : " << wire_ok << " ok, " << wire_fail << " failed\n"
                  << "  Hygiene gate   : " << hygiene_ok << " ok, " << hygiene_fail << " failed\n";
        if (refactor_limit > 0) {
            std::cout << "  Refactor rt    : " << refactor_ok << " ok, " << refactor_fail
                      << " failed (of " << refactor_checked << ")\n";
        }
        std::cout << "  Entities       : " << total_entries << " entries, "
                  << total_containers << " containers\n"
                  << "  Bytes          : text " << total_text_bytes << ", vslb "
                  << total_vslb_bytes << "\n";
        if (split.total() > 0) {
            std::cout << "  Encode split   : structured " << split.structured_chars
                      << " chars, hex " << split.hex_chars << " chars in "
                      << split.hex_fields << " field(s)  =>  hex "
                      << split.hex_pct() << "%\n";
        }
        if (parsed > 0) {
            std::cout << "  Closure        : text "
                      << (100.0 * static_cast<double>(text_ok) / static_cast<double>(parsed))
                      << "%, wire "
                      << (100.0 * static_cast<double>(wire_ok) / static_cast<double>(parsed))
                      << "%\n";
        }
        auto line = [&](const char* name, std::vector<double>& v) {
            std::cout << "  " << name << " ms  p50=" << pct(v, 0.5) << " p95=" << pct(v, 0.95)
                      << " max=" << pct(v, 1.0) << "\n";
        };
        line("read   ", read_ms);
        line("export ", export_ms);
        line("print  ", print_ms);
        line("parse  ", parse_ms);
        line("encode ", encode_ms);
        line("decode ", decode_ms);

        if (!err_counts.empty()) {
            std::cout << "  Errors:\n";
            for (const auto& [msg, n] : err_counts) {
                std::cout << "    " << n << " x " << msg << "\n";
            }
        }
        return (read_fail == 0 && text_fail == 0 && wire_fail == 0 && hygiene_fail == 0 &&
                refactor_fail == 0)
                   ? 0
                   : 1;
    }

    print_usage();
    return 2;
}

int main(int argc, char** argv) {
    try { return run_cli(argc, argv); }
    catch (const std::exception& e) { std::cerr << "error: " << e.what() << '\n'; return 1; }
}
