#include "vsl/ext/detail_schema/detail_projector.hpp"
#include "vsl/ext/ue_asset/atomic_write.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/dirty_manifest.hpp"
#include "vsl/ext/ue_asset/event_graph.hpp"
#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/ext/ue_asset/payload_index.hpp"
#include "vsl/ext/ue_asset/ue_extension.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"
#include "vsl/model/diff.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"
#include "vsl/wire/vslb.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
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
        out = vsl::wire::decode(bytes);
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
        size_t ii = static_cast<size_t>(-exp.class_index - 1);
        if (ii < pkg.imports.size()) return pkg.imports[ii].object_name;
    } else if (exp.class_index > 0) {
        size_t ei = static_cast<size_t>(exp.class_index - 1);
        if (ei < pkg.exports.size()) return pkg.exports[ei].object_name;
    }
    return "UObject";
}

void print_usage() {
    std::cerr << "Usage:\n"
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
              << "  vsl-ue export <in.uasset> [--pkg </game/asset>] [--serialization-view] [--decode-props] [--bootstrap <snapshot>] [--codecs <dir>] [--fork-codecs <dir>] [--override-codecs <dir>] [--out <out.vsl|out.vslb>]\n"
              << "  vsl-ue scan <dir> [--codecs <dir>] [--fork-codecs <dir>] [--override-codecs <dir>]... [--limit N] [--ue4-ver V] [--ue5-ver V]\n"
              << "  vsl-ue inspect <in.uasset> [--export <idx|name>] [--detail <detail.vsl>] [--view <name>] [--out <out.json>]\n"
              << "  vsl-ue patch-prop <in.uasset|.umap> --export <idx|name> --prop <Name> --type <bool|i32|u32|f32|f64|str> --value <Val> --out <out.uasset|.umap> [--mark-dirty] [--dirty-manifest <path>] [--history-dir <dir> [--history-keep N]]\n"
              << "  vsl-ue add-prop <in.uasset|.umap> --export <idx|name> --prop <Name> --type <bool|i32|u32|f32|f64|str|name|enum|obj> --value <Val> [--array-index N] [--bootstrap <snapshot> --class <ClassPath>] --out <out.uasset|.umap> [--mark-dirty] [--dirty-manifest <path>] [--history-dir <dir> [--history-keep N]]\n"
              << "  vsl-ue rm-prop <in.uasset|.umap> --export <idx|name> --prop <Name> [--array-index N] --out <out.uasset|.umap> [--mark-dirty] [--dirty-manifest <path>] [--history-dir <dir> [--history-keep N]]\n"
              << "  vsl-ue payload <in.uasset|.umap> [--json|--emit-ref [--verbose]] [--get <idx|id-prefix> --out <file> [--raw] [--oodle <lib>]] [--replace <idx|id-prefix> --from <file> --out <out.uasset|.umap> [--history-dir <dir> [--history-keep N]]]\n"
              << "  vsl-ue rebuild <in.vsl|in.vslb> [--base <orig.uasset>] --out <out.uasset> [--history-dir <dir> [--history-keep N]]\n"
              << "  vsl-ue patch <orig.uasset> <delta.vsld> --out <patched.uasset> [--history-dir <dir> [--history-keep N]]\n";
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

int run_deps_cli(int argc, char** argv);
int run_bp_cli(int argc, char** argv);

int main(int argc, char** argv) {
    if (argc < 3) {
        print_usage();
        return 2;
    }
    std::string cmd = argv[1];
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
    std::string view_name = "default";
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
    vsl::ext::ue_asset::i32 prop_array_index = 0;
    bool mark_dirty = false;
    bool payload_raw = false;
    bool payload_json = false;
    bool payload_emit_ref = false;
    bool payload_verbose = false;
    bool decode_props = false;
    bool serialization_view = false;
    size_t refactor_limit = 0;
    size_t scan_limit = 0;
    vsl::ext::ue_asset::PackageReadOptions read_opts;

    for (int i = 2; i < argc; ++i) {
        std::string a = argv[i];
        auto need_val = [&](const char* opt) -> const char* {
            if (i + 1 >= argc) {
                std::cerr << "error: missing value for " << opt << "\n";
                return nullptr;
            }
            return argv[++i];
        };
        if (a == "--serialization-view" && cmd == "export") serialization_view = true;
        else if (a == "--out") { const char* v = need_val("--out"); if (!v) return 2; out_path = v; }
        else if (a == "--base") { const char* v = need_val("--base"); if (!v) return 2; base_path = v; }
        else if (a == "--pkg") { const char* v = need_val("--pkg"); if (!v) return 2; pkg_path = v; }
        else if (a == "--codecs") { const char* v = need_val("--codecs"); if (!v) return 2; codec_dirs.additions.emplace_back(v); }
        else if (a == "--bootstrap" && (cmd == "scan" || cmd == "export" || cmd == "add-prop")) { const char* v = need_val("--bootstrap"); if (!v) return 2; bootstrap_files.engine.emplace_back(v); }
        else if (a == "--fork-bootstrap" && (cmd == "scan" || cmd == "export")) { const char* v = need_val("--fork-bootstrap"); if (!v) return 2; bootstrap_files.fork_overrides.emplace_back(v); }
        else if (a == "--override-bootstrap" && (cmd == "scan" || cmd == "export")) { const char* v = need_val("--override-bootstrap"); if (!v) return 2; bootstrap_files.project_overrides.emplace_back(v); }
        else if (a == "--fork-codecs") { const char* v = need_val("--fork-codecs"); if (!v) return 2; codec_dirs.fork_overrides.emplace_back(v); }
        else if (a == "--override-codecs") { const char* v = need_val("--override-codecs"); if (!v) return 2; codec_dirs.project_overrides.emplace_back(v); }
        else if (a == "--detail") { const char* v = need_val("--detail"); if (!v) return 2; detail_path = v; }
        else if (a == "--view") { const char* v = need_val("--view"); if (!v) return 2; view_name = v; }
        else if (a == "--export") { const char* v = need_val("--export"); if (!v) return 2; export_sel = v; }
        else if (a == "--prop") { const char* v = need_val("--prop"); if (!v) return 2; prop_name = v; }
        else if (a == "--type") { const char* v = need_val("--type"); if (!v) return 2; prop_type = v; }
        else if (a == "--value") { const char* v = need_val("--value"); if (!v) return 2; prop_val = v; }
        else if (a == "--dirty-manifest") { const char* v = need_val("--dirty-manifest"); if (!v) return 2; dirty_manifest_path = v; }
        else if (a == "--history-dir") { const char* v = need_val("--history-dir"); if (!v) return 2; history_dir = v; }
        else if (a == "--history-keep") { const char* v = need_val("--history-keep"); if (!v) return 2; history_keep = static_cast<size_t>(std::strtoull(v, nullptr, 10)); }
        else if (a == "--array-index") { const char* v = need_val("--array-index"); if (!v) return 2; prop_array_index = static_cast<vsl::ext::ue_asset::i32>(std::strtol(v, nullptr, 0)); }
        else if (a == "--class") { const char* v = need_val("--class"); if (!v) return 2; bootstrap_class = v; }
        else if (a == "--mark-dirty") mark_dirty = true;
        else if (a == "--get") { const char* v = need_val("--get"); if (!v) return 2; payload_get = v; }
        else if (a == "--replace") { const char* v = need_val("--replace"); if (!v) return 2; payload_replace = v; }
        else if (a == "--from") { const char* v = need_val("--from"); if (!v) return 2; payload_from = v; }
        else if (a == "--oodle") { const char* v = need_val("--oodle"); if (!v) return 2; oodle_lib = v; }
        else if (a == "--raw") payload_raw = true;
        else if (a == "--json") payload_json = true;
        else if (a == "--emit-ref") payload_emit_ref = true;
        else if (a == "--verbose") payload_verbose = true;
        else if (a == "--limit") { const char* v = need_val("--limit"); if (!v) return 2; scan_limit = static_cast<size_t>(std::strtoull(v, nullptr, 10)); }
        else if (a == "--ue4-ver") { const char* v = need_val("--ue4-ver"); if (!v) return 2; read_opts.override_ue4_version = std::atoi(v); }
        else if (a == "--ue5-ver") { const char* v = need_val("--ue5-ver"); if (!v) return 2; read_opts.override_ue5_version = std::atoi(v); }
        else if (a == "--decode-props") decode_props = true;
        else if (a == "--refactor") { const char* v = need_val("--refactor"); if (!v) return 2; refactor_limit = std::strtoull(v, nullptr, 10); }
        else pos.push_back(std::move(a));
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
            std::ofstream ofs(out_path, std::ios::binary);
            ofs << vsl;
            if (!ofs) {
                std::cerr << "error: cannot write " << out_path << "\n";
                return 1;
            }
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
        if (codec_dirs.additions.empty()) codec_dirs.additions.emplace_back(VSL_UE_PROFILES "/built-in/serialization/codecs");
    }
    if ((cmd == "scan" || cmd == "export") && (!codec_dirs.additions.empty() ||
        !codec_dirs.fork_overrides.empty() || !codec_dirs.project_overrides.empty())) {
        std::string error;
        if (bootstrap_files.engine.empty()) vsl::ext::ue_asset::register_graph_pin_codec(codec_reg);
        if (!codec_reg.load_directories(codec_dirs, error)) {
            std::cerr << "error: " << error << "\n";
            return 1;
        }
        codec_ptr = &codec_reg;
        decode_props = true;
    }

    if (cmd == "scan" && pos.size() == 1) {
        namespace fs = std::filesystem;
        std::error_code ec;
        size_t total = 0, pkg_ok = 0, pkg_fail = 0;
        size_t total_exports = 0, prop_ok = 0, total_props = 0, patchable_props = 0;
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
                if (exp.raw_tail.empty()) continue;
                std::span<const vsl::u8> slice = exp.raw_tail;
                const bool bounded = exp.script_end_offset > exp.script_start_offset &&
                                     exp.script_end_offset <= exp.raw_tail.size();
                if (bounded) {
                    slice = std::span<const vsl::u8>(exp.raw_tail.data() + exp.script_start_offset,
                                                     exp.script_end_offset - exp.script_start_offset);
                }
                vsl::ext::ue_asset::TaggedPropertyBlock blk;
                std::string perr;
                if (vsl::ext::ue_asset::decode_tagged_properties(pkg, slice, blk, perr)) {
                    ++prop_ok;
                    if (codec_ptr) {
                        size_t start = bounded ? exp.script_end_offset : blk.bytes_consumed;
                        if (start < exp.raw_tail.size()) {
                            auto r = codec_ptr->read_export_tail(pkg, exp, std::span<const vsl::u8>(exp.raw_tail).subspan(start));
                            using Status = vsl::ext::ue_asset::TailReadResult::Status;
                            if (r.status == Status::Unregistered)
                                ++missing[r.target.empty() ? "<unresolved>" : r.target];
                            ++tail_counts[r.status == Status::Unregistered ? "unregistered" :
                                r.target + (r.status == Status::Decoded ? " decoded" : " rejected")];
                        }
                    }
                    total_props += blk.props.size();
                    for (const auto& pr : blk.props) {
                        if (pr.is_in_place_patchable) ++patchable_props;
                    }
                }
            }
        }

        std::cout << "Scan root: " << pos[0] << "\n"
                  << "  Files scanned : " << total << " (parsed: " << pkg_ok << ", failed: " << pkg_fail << ")\n"
                  << "  Versions      : UE4=" << ue4_pkgs << ", UE5=" << ue5_pkgs
                  << ", with CustomVersions=" << cv_pkgs << "\n"
                  << "  Exports       : " << total_exports << " (tagged-props decoded: " << prop_ok
                  << ", total props: " << total_props
                  << ", in-place patchable: " << patchable_props << ")\n";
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
        if (pkg.exports.empty()) {
            std::cerr << "error: package has no exports\n";
            return 1;
        }
        size_t exp_idx = 0;
        if (!export_sel.empty()) {
            char* end = nullptr;
            unsigned long idx = std::strtoul(export_sel.c_str(), &end, 10);
            if (end && *end == '\0' && idx < pkg.exports.size()) {
                exp_idx = static_cast<size_t>(idx);
            } else {
                bool found = false;
                for (size_t i = 0; i < pkg.exports.size(); ++i) {
                    if (pkg.exports[i].object_name == export_sel) { exp_idx = i; found = true; break; }
                }
                if (!found) {
                    std::cerr << "error: export '" << export_sel << "' not found\n";
                    return 1;
                }
            }
        }
        const auto& exp = pkg.exports[exp_idx];
        const std::string cls_name = resolve_export_class(pkg, exp);

        std::span<const vsl::u8> slice = exp.raw_tail;
        if (exp.script_end_offset > exp.script_start_offset &&
            exp.script_end_offset <= exp.raw_tail.size()) {
            slice = std::span<const vsl::u8>(exp.raw_tail.data() + exp.script_start_offset,
                                             exp.script_end_offset - exp.script_start_offset);
        }
        vsl::ext::ue_asset::TaggedPropertyBlock blk;
        std::string perr;
        (void)vsl::ext::ue_asset::decode_tagged_properties(pkg, slice, blk, perr);

        // Synthesize reflected Class schema + live instance Model from decoded Tagged Properties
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
        for (size_t k = 0; k < blk.props.size(); ++k) {
            const auto& pr = blk.props[k];
            const auto& safe = keys[k];
            std::string ty = pr.type_nodes.empty() ? "unknown" : pr.type_nodes[0].name;
            if (!pr.is_in_place_patchable) {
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
        vsl::ext::detail_schema::ProjectOptions popts;
        popts.view_name = view_name;
        auto tree = dreg.project(safe_cls, &inst_parsed.model, popts);
        std::string json = vsl::ext::detail_schema::detail_tree_to_json(tree);
        if (!out_path.empty()) {
            std::ofstream ofs(out_path, std::ios::binary);
            ofs << json << "\n";
        } else {
            std::cout << json << "\n";
        }
        return 0;
    }

    if (cmd == "patch-prop" && pos.size() == 1 && !prop_name.empty() && !prop_type.empty() &&
        !prop_val.empty() && !out_path.empty()) {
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
        if (!export_sel.empty()) {
            char* end = nullptr;
            unsigned long idx = std::strtoul(export_sel.c_str(), &end, 10);
            if (end && *end == '\0' && idx < pkg.exports.size()) {
                exp_idx = static_cast<size_t>(idx);
            } else {
                bool found = false;
                for (size_t i = 0; i < pkg.exports.size(); ++i) {
                    if (pkg.exports[i].object_name == export_sel) { exp_idx = i; found = true; break; }
                }
                if (!found) {
                    std::cerr << "error: export '" << export_sel << "' not found\n";
                    return 1;
                }
            }
        }
        if (exp_idx >= pkg.exports.size()) {
            std::cerr << "error: export index out of range\n";
            return 1;
        }
        const auto& exp = pkg.exports[exp_idx];
        size_t slice_off = static_cast<size_t>(exp.serial_offset);
        size_t slice_len = exp.raw_tail.size();
        if (exp.script_end_offset > exp.script_start_offset &&
            exp.script_end_offset <= exp.raw_tail.size()) {
            slice_off += static_cast<size_t>(exp.script_start_offset);
            slice_len = static_cast<size_t>(exp.script_end_offset - exp.script_start_offset);
        }
        if (slice_off + slice_len > bytes.size()) {
            std::cerr << "error: export slice out of bounds\n";
            return 1;
        }

        std::vector<vsl::u8> val_bytes;
        bool variable_len = false;
        if (prop_type == "bool") {
            vsl::u8 b = (prop_val == "true" || prop_val == "1") ? 1u : 0u;
            val_bytes.push_back(b);
        } else if (prop_type == "i32") {
            std::int32_t v = static_cast<std::int32_t>(std::strtol(prop_val.c_str(), nullptr, 0));
            val_bytes.resize(4); std::memcpy(val_bytes.data(), &v, 4);
        } else if (prop_type == "u32") {
            vsl::u32 v = static_cast<vsl::u32>(std::strtoul(prop_val.c_str(), nullptr, 0));
            val_bytes.resize(4); std::memcpy(val_bytes.data(), &v, 4);
        } else if (prop_type == "f32") {
            float v = std::strtof(prop_val.c_str(), nullptr);
            val_bytes.resize(4); std::memcpy(val_bytes.data(), &v, 4);
        } else if (prop_type == "f64") {
            double v = std::strtod(prop_val.c_str(), nullptr);
            val_bytes.resize(8); std::memcpy(val_bytes.data(), &v, 8);
        } else if (prop_type == "str") {
            val_bytes = vsl::ext::ue_asset::encode_fstring_bytes(prop_val);
            variable_len = true;
        } else {
            std::cerr << "error: unsupported --type '" << prop_type << "' (use bool|i32|u32|f32|f64|str)\n";
            return 2;
        }

        std::vector<vsl::u8> out_bytes;
        bool saved_hash_updated = false;
        if (variable_len) {
            std::vector<vsl::u8> new_exp;
            const auto exp_span = std::span<const vsl::u8>(bytes.data() + slice_off, slice_len);
            if (!vsl::ext::ue_asset::rewrite_tagged_property(pkg, exp_span, prop_name, val_bytes, new_exp, err)) {
                std::cerr << "error: " << err << "\n";
                return 1;
            }
            vsl::ext::ue_asset::ExportRewrite edit;
            edit.export_index = exp_idx;
            if (exp.script_end_offset > exp.script_start_offset &&
                exp.script_end_offset <= exp.raw_tail.size()) {
                edit.bytes = exp.raw_tail;
                edit.bytes.erase(edit.bytes.begin() + static_cast<std::ptrdiff_t>(exp.script_start_offset),
                                 edit.bytes.begin() + static_cast<std::ptrdiff_t>(exp.script_end_offset));
                edit.bytes.insert(edit.bytes.begin() + static_cast<std::ptrdiff_t>(exp.script_start_offset),
                                  new_exp.begin(), new_exp.end());
                edit.update_script_offsets = true;
                edit.script_start_offset = exp.script_start_offset;
                edit.script_end_offset = exp.script_start_offset + new_exp.size();
            } else {
                edit.bytes = std::move(new_exp);
            }
            if (!vsl::ext::ue_asset::rewrite_ue_uasset_exports(
                    bytes, std::span<const vsl::ext::ue_asset::ExportRewrite>(&edit, 1),
                    out_bytes, err, read_opts)) {
                std::cerr << "error: " << err << "\n";
                return 1;
            }
            vsl::ext::ue_asset::RealPackageLayout layout;
            if (vsl::ext::ue_asset::inspect_real_package_layout(out_bytes, layout, err, read_opts)) {
                saved_hash_updated = layout.has_saved_hash;
            }
        } else {
            out_bytes = bytes;
            if (!vsl::ext::ue_asset::patch_tagged_property_in_place(
                    pkg, std::span<vsl::u8>(out_bytes.data() + slice_off, slice_len),
                    prop_name, val_bytes, err)) {
                std::cerr << "error: " << err << "\n";
                return 1;
            }
            vsl::ext::ue_asset::RealPackageLayout layout;
            if (vsl::ext::ue_asset::inspect_real_package_layout(out_bytes, layout, err, read_opts) &&
                layout.has_saved_hash) {
                if (!vsl::ext::ue_asset::update_package_saved_hash(out_bytes, layout)) {
                    std::cerr << "error: failed to update SavedHash\n";
                    return 1;
                }
                saved_hash_updated = true;
            }
        }

        if (mark_dirty) {
            const vsl::ext::ue_asset::i32 flags =
                (pkg.summary.asset_registry_offset > 0)
                    ? vsl::ext::ue_asset::kVerySLDirtyRescanAssetRegistry
                    : vsl::ext::ue_asset::kVerySLDirtyResavePackage;
            std::vector<vsl::u8> stamped;
            if (!vsl::ext::ue_asset::set_ue_uasset_custom_version(
                    out_bytes, vsl::ext::ue_asset::kVerySLCustomVersionGuidHex, flags,
                    stamped, err, read_opts)) {
                std::cerr << "error: failed to stamp VerySL CustomVersion: " << err << "\n";
                return 1;
            }
            out_bytes.swap(stamped);
        }

        vsl::ext::ue_asset::PackageData check_pkg;
        if (!vsl::ext::ue_asset::read_package(out_bytes, check_pkg, err, read_opts)) {
            std::cerr << "error: rewritten package verification failed: " << err << "\n";
            return 1;
        }
        if (pkg.summary.asset_registry_offset > 0) {
            std::cerr << "warning: package contains AssetRegistryData; resave in editor if indexed tags changed\n";
        }
        vsl::ext::ue_asset::AtomicWriteOptions write_opts;
        write_opts.history_dir = history_dir;
        write_opts.max_history_per_asset = history_keep;
        if (!write_bytes(out_path, out_bytes, write_opts)) {
            return 1;
        }
        if (!dirty_manifest_path.empty()) {
            vsl::ext::ue_asset::DirtyManifest manifest;
            std::string dm_err;
            std::ifstream dm_check(std::filesystem::path(dirty_manifest_path), std::ios::binary);
            if (dm_check.good()) {
                dm_check.close();
                if (!vsl::ext::ue_asset::load_dirty_manifest(dirty_manifest_path, manifest, dm_err)) {
                    std::cerr << "error: " << dm_err << "\n";
                    return 1;
                }
            }
            const bool has_ar = (pkg.summary.asset_registry_offset > 0);
            vsl::ext::ue_asset::DirtyEntry entry;
            entry.package_path = out_path;
            entry.action = has_ar ? vsl::ext::ue_asset::DirtyAction::RescanAssetRegistry
                                  : vsl::ext::ue_asset::DirtyAction::ResavePackage;
            entry.reason = "patch-prop " + exp.object_name + "." + prop_name;
            entry.saved_hash_hex = check_pkg.summary.saved_hash_hex;
            vsl::ext::ue_asset::upsert_dirty_entry(manifest, std::move(entry));
            if (!vsl::ext::ue_asset::save_dirty_manifest(dirty_manifest_path, manifest, dm_err)) {
                std::cerr << "error: " << dm_err << "\n";
                return 1;
            }
        }
        std::cout << "Patched " << exp.object_name << "." << prop_name
                  << " (" << out_bytes.size() << " bytes"
                  << (saved_hash_updated ? ", SavedHash updated" : "") << ")\n";
        return 0;
    }

    if ((cmd == "add-prop" || cmd == "rm-prop") && pos.size() == 1 && !prop_name.empty() && !out_path.empty()) {
        if (cmd == "add-prop" && (prop_type.empty() || prop_val.empty())) {
            std::cerr << "error: add-prop requires --type and --value\n";
            return 2;
        }
        std::vector<vsl::u8> bytes;
        if (!read_bytes(pos[0], bytes)) {
            std::cerr << "error: cannot read " << pos[0] << "\n";
            return 1;
        }
        std::string err;
        vsl::ext::ue_asset::PackageData pkg;
        if (!vsl::ext::ue_asset::read_package(bytes, pkg, err, read_opts)) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }
        size_t exp_idx = 0;
        if (!export_sel.empty()) {
            char* end = nullptr;
            unsigned long idx = std::strtoul(export_sel.c_str(), &end, 10);
            if (end && *end == '\0' && idx < pkg.exports.size()) {
                exp_idx = static_cast<size_t>(idx);
            } else {
                bool found = false;
                for (size_t i = 0; i < pkg.exports.size(); ++i) {
                    if (pkg.exports[i].object_name == export_sel) { exp_idx = i; found = true; break; }
                }
                if (!found) {
                    std::cerr << "error: export '" << export_sel << "' not found\n";
                    return 1;
                }
            }
        }
        if (exp_idx >= pkg.exports.size()) {
            std::cerr << "error: export index out of range\n";
            return 1;
        }

        std::vector<vsl::u8> working = bytes;
        std::vector<vsl::u8> new_exp;
        if (cmd == "add-prop") {
            vsl::ext::ue_asset::PropertyWriteSpec spec;
            spec.name = prop_name;
            spec.array_index = prop_array_index;
            std::string type_name;
            if (prop_type == "bool") {
                type_name = "BoolProperty";
                spec.bool_val = (prop_val == "true" || prop_val == "1");
            } else if (prop_type == "i32") {
                type_name = "IntProperty";
                std::int32_t v = static_cast<std::int32_t>(std::strtol(prop_val.c_str(), nullptr, 0));
                spec.payload.resize(4); std::memcpy(spec.payload.data(), &v, 4);
            } else if (prop_type == "u32") {
                type_name = "UInt32Property";
                vsl::u32 v = static_cast<vsl::u32>(std::strtoul(prop_val.c_str(), nullptr, 0));
                spec.payload.resize(4); std::memcpy(spec.payload.data(), &v, 4);
            } else if (prop_type == "f32") {
                type_name = "FloatProperty";
                float v = std::strtof(prop_val.c_str(), nullptr);
                spec.payload.resize(4); std::memcpy(spec.payload.data(), &v, 4);
            } else if (prop_type == "f64") {
                type_name = "DoubleProperty";
                double v = std::strtod(prop_val.c_str(), nullptr);
                spec.payload.resize(8); std::memcpy(spec.payload.data(), &v, 8);
            } else if (prop_type == "str") {
                type_name = "StrProperty";
                spec.payload = vsl::ext::ue_asset::encode_fstring_bytes(prop_val);
            } else if (prop_type == "name") {
                type_name = "NameProperty";
            } else if (prop_type == "enum") {
                type_name = "EnumProperty";
            } else if (prop_type == "obj") {
                type_name = "ObjectProperty";
                spec.payload = vsl::ext::ue_asset::encode_object_property_bytes(
                    static_cast<vsl::ext::ue_asset::i32>(std::strtol(prop_val.c_str(), nullptr, 0)));
            } else {
                std::cerr << "error: unsupported --type '" << prop_type << "'\n";
                return 2;
            }
            spec.type_nodes = {{type_name, 0}};

            std::vector<std::string> req_names;
            vsl::ext::ue_asset::collect_required_names(spec, req_names);
            if (prop_type == "name" || prop_type == "enum") {
                req_names.push_back(prop_val);
            }
            std::vector<vsl::ext::ue_asset::i32> name_indices;
            if (!vsl::ext::ue_asset::append_ue_uasset_names(working, req_names, working, name_indices, err, read_opts)) {
                std::cerr << "error: failed to append NameMap entries: " << err << "\n";
                return 1;
            }
            if (!vsl::ext::ue_asset::read_package(working, pkg, err, read_opts)) {
                std::cerr << "error: " << err << "\n";
                return 1;
            }
            if (prop_type == "name") {
                if (!vsl::ext::ue_asset::encode_fname_bytes(pkg, prop_val, spec.payload, err)) {
                    std::cerr << "error: " << err << "\n";
                    return 1;
                }
            } else if (prop_type == "enum") {
                if (!vsl::ext::ue_asset::encode_enum_property_bytes(pkg, prop_val, spec.payload, err)) {
                    std::cerr << "error: " << err << "\n";
                    return 1;
                }
            }
            const auto& exp = pkg.exports[exp_idx];
            size_t slice_off = static_cast<size_t>(exp.serial_offset);
            size_t slice_len = exp.raw_tail.size();
            if (exp.script_end_offset > exp.script_start_offset &&
                exp.script_end_offset <= exp.raw_tail.size()) {
                slice_off += static_cast<size_t>(exp.script_start_offset);
                slice_len = static_cast<size_t>(exp.script_end_offset - exp.script_start_offset);
            }
            const auto exp_span = std::span<const vsl::u8>(working.data() + slice_off, slice_len);
            if (!bootstrap_files.engine.empty() && !bootstrap_class.empty()) {
                vsl::ext::ue_asset::BootstrapRegistry reg;
                if (!reg.load_files(bootstrap_files, err) ||
                    !vsl::ext::ue_asset::add_or_replace_tagged_property_with_bootstrap(
                        pkg, reg, bootstrap_class, exp_span, std::move(spec), new_exp, err)) {
                    std::cerr << "error: " << err << "\n";
                    return 1;
                }
            } else if (!vsl::ext::ue_asset::add_or_replace_tagged_property(
                           pkg, exp_span, spec, new_exp, err)) {
                std::cerr << "error: " << err << "\n";
                return 1;
            }
        } else {
            const auto& exp = pkg.exports[exp_idx];
            size_t slice_off = static_cast<size_t>(exp.serial_offset);
            size_t slice_len = exp.raw_tail.size();
            if (exp.script_end_offset > exp.script_start_offset &&
                exp.script_end_offset <= exp.raw_tail.size()) {
                slice_off += static_cast<size_t>(exp.script_start_offset);
                slice_len = static_cast<size_t>(exp.script_end_offset - exp.script_start_offset);
            }
            const auto exp_span = std::span<const vsl::u8>(working.data() + slice_off, slice_len);
            if (!vsl::ext::ue_asset::remove_tagged_property(
                    pkg, exp_span, prop_name, new_exp, err, prop_array_index)) {
                std::cerr << "error: " << err << "\n";
                return 1;
            }
        }

        const auto& exp = pkg.exports[exp_idx];
        vsl::ext::ue_asset::ExportRewrite edit;
        edit.export_index = exp_idx;
        if (exp.script_end_offset > exp.script_start_offset &&
            exp.script_end_offset <= exp.raw_tail.size()) {
            edit.bytes = exp.raw_tail;
            edit.bytes.erase(edit.bytes.begin() + static_cast<std::ptrdiff_t>(exp.script_start_offset),
                             edit.bytes.begin() + static_cast<std::ptrdiff_t>(exp.script_end_offset));
            edit.bytes.insert(edit.bytes.begin() + static_cast<std::ptrdiff_t>(exp.script_start_offset),
                              new_exp.begin(), new_exp.end());
            edit.update_script_offsets = true;
            edit.script_start_offset = exp.script_start_offset;
            edit.script_end_offset = exp.script_start_offset + new_exp.size();
        } else {
            edit.bytes = std::move(new_exp);
        }
        std::vector<vsl::u8> out_bytes;
        if (!vsl::ext::ue_asset::rewrite_ue_uasset_exports(
                working, std::span<const vsl::ext::ue_asset::ExportRewrite>(&edit, 1),
                out_bytes, err, read_opts)) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }
        if (mark_dirty) {
            const vsl::ext::ue_asset::i32 flags =
                (pkg.summary.asset_registry_offset > 0)
                    ? vsl::ext::ue_asset::kVerySLDirtyRescanAssetRegistry
                    : vsl::ext::ue_asset::kVerySLDirtyResavePackage;
            std::vector<vsl::u8> stamped;
            if (!vsl::ext::ue_asset::set_ue_uasset_custom_version(
                    out_bytes, vsl::ext::ue_asset::kVerySLCustomVersionGuidHex, flags,
                    stamped, err, read_opts)) {
                std::cerr << "error: failed to stamp VerySL CustomVersion: " << err << "\n";
                return 1;
            }
            out_bytes.swap(stamped);
        }
        vsl::ext::ue_asset::PackageData check_pkg;
        if (!vsl::ext::ue_asset::read_package(out_bytes, check_pkg, err, read_opts)) {
            std::cerr << "error: rewritten package verification failed: " << err << "\n";
            return 1;
        }
        vsl::ext::ue_asset::AtomicWriteOptions write_opts;
        write_opts.history_dir = history_dir;
        write_opts.max_history_per_asset = history_keep;
        if (!write_bytes(out_path, out_bytes, write_opts)) return 1;
        if (!dirty_manifest_path.empty()) {
            vsl::ext::ue_asset::DirtyManifest manifest;
            std::string dm_err;
            std::ifstream dm_check(std::filesystem::path(dirty_manifest_path), std::ios::binary);
            if (dm_check.good()) {
                dm_check.close();
                if (!vsl::ext::ue_asset::load_dirty_manifest(dirty_manifest_path, manifest, dm_err)) {
                    std::cerr << "error: " << dm_err << "\n";
                    return 1;
                }
            }
            const bool has_ar = (pkg.summary.asset_registry_offset > 0);
            vsl::ext::ue_asset::DirtyEntry entry;
            entry.package_path = out_path;
            entry.action = has_ar ? vsl::ext::ue_asset::DirtyAction::RescanAssetRegistry
                                  : vsl::ext::ue_asset::DirtyAction::ResavePackage;
            entry.reason = cmd + " " + exp.object_name + "." + prop_name;
            entry.saved_hash_hex = check_pkg.summary.saved_hash_hex;
            vsl::ext::ue_asset::upsert_dirty_entry(manifest, std::move(entry));
            if (!vsl::ext::ue_asset::save_dirty_manifest(dirty_manifest_path, manifest, dm_err)) {
                std::cerr << "error: " << dm_err << "\n";
                return 1;
            }
        }
        std::cout << (cmd == "add-prop" ? "Added " : "Removed ")
                  << exp.object_name << "." << prop_name
                  << " (" << out_bytes.size() << " bytes)\n";
        return 0;
    }

    if (cmd == "payload" && pos.size() == 1) {
        std::string err;
        if (!payload_replace.empty()) {
            if (payload_from.empty() || out_path.empty()) {
                std::cerr << "error: payload --replace requires --from <file> and --out <out.uasset|.umap>\n";
                return 2;
            }
            std::vector<vsl::u8> orig_bytes, new_raw, out_bytes;
            if (!read_bytes(pos[0], orig_bytes)) {
                std::cerr << "error: cannot read " << pos[0] << "\n";
                return 1;
            }
            if (!read_bytes(payload_from, new_raw)) {
                std::cerr << "error: cannot read " << payload_from << "\n";
                return 1;
            }
            const std::string needle =
                (payload_replace.front() == '#' ||
                 payload_replace.find_first_not_of("0123456789") != std::string::npos)
                    ? payload_replace
                    : ("#" + payload_replace);
            std::string new_id;
            if (!vsl::ext::ue_asset::replace_trailer_payload(
                    orig_bytes, needle, new_raw, out_bytes, new_id, err, read_opts)) {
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
            if (out_path.empty()) {
                std::cerr << "error: payload --get requires --out <file>\n";
                return 2;
            }
            vsl::ext::ue_asset::ResolvedPayload resolved;
            const std::string needle = (payload_get.front() == '#' || payload_get.find_first_not_of("0123456789") != std::string::npos)
                                           ? payload_get
                                           : ("#" + payload_get);
            if (!vsl::ext::ue_asset::resolve_payload(index, needle, resolved, err)) {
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
        if (payload_json) {
            std::cout << "{\"file\":\"" << pos[0] << "\",\"savedHash\":\"" << index.saved_hash_hex
                      << "\",\"trailerOffset\":" << index.trailer.trailer_offset
                      << ",\"trailerVersion\":" << index.trailer.version
                      << ",\"payloads\":[";
        }
        for (size_t i = 0; i < index.trailer.payloads.size(); ++i) {
            vsl::ext::ue_asset::ResolvedPayload r;
            std::string rerr;
            vsl::ext::ue_asset::resolve_payload(index, "#" + std::to_string(i), r, rerr);
            std::string herr;
            vsl::ext::ue_asset::read_payload_header(pos[0], r, herr);
            if (payload_emit_ref) {
                std::cout << vsl::ext::ue_asset::format_data_ref(r, payload_verbose) << "\n";
            } else if (payload_json) {
                if (i > 0) std::cout << ",";
                std::cout << "{\"index\":" << i
                          << ",\"id\":\"" << r.id_hex << "\""
                          << ",\"access\":\"" << vsl::ext::ue_asset::access_mode_name(r.access_mode) << "\""
                          << ",\"codec\":\"" << vsl::ext::ue_asset::compression_method_name(r.compression) << "\""
                          << ",\"offset\":" << r.file_offset
                          << ",\"compressedSize\":" << r.compressed_size
                          << ",\"rawSize\":" << r.raw_size << "}";
            } else {
                std::cout << "[" << i << "] " << r.id_hex
                          << " access=" << vsl::ext::ue_asset::access_mode_name(r.access_mode)
                          << " codec=" << vsl::ext::ue_asset::compression_method_name(r.compression)
                          << " offset=" << r.file_offset
                          << " comp=" << r.compressed_size
                          << " raw=" << r.raw_size << "\n";
            }
        }
        if (payload_json) std::cout << "]}\n";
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
        if (!vsl::ext::ue_asset::read_package(bytes, pkg, err, read_opts)) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }
        const auto path = pkg_path.empty() ? "/game/asset" : pkg_path;
        vsl::Model m = serialization_view
            ? vsl::ext::ue_asset::export_serialization_model(pkg, path, decode_props, codec_ptr)
            : vsl::ext::ue_asset::export_package_to_model(pkg, path, true, codec_ptr);
        if (!out_path.empty()) {
            if (out_path.size() >= 5 && out_path.substr(out_path.size() - 5) == ".vslb") {
                if (!write_bytes(out_path, vsl::wire::encode(m, true))) return 1;
            } else {
                std::ofstream ofs(out_path, std::ios::binary);
                ofs << vsl::text::print_model(m);
            }
        } else {
            std::cout << vsl::text::print_model(m);
        }
        return 0;
    }

    if (cmd == "rebuild" && pos.size() == 1 && !out_path.empty()) {
        vsl::Model m;
        if (!load_model_file(pos[0], m)) return 1;
        vsl::ext::ue_asset::PackageData base_pkg;
        const vsl::ext::ue_asset::PackageData* base_ptr = nullptr;
        if (!base_path.empty()) {
            std::vector<vsl::u8> bbytes;
            std::string berr;
            if (!read_bytes(base_path, bbytes) ||
                !vsl::ext::ue_asset::read_package(bbytes, base_pkg, berr, read_opts)) {
                std::cerr << "error: invalid base uasset " << base_path << "\n";
                return 1;
            }
            base_ptr = &base_pkg;
        }
        vsl::ext::ue_asset::PackageData rebuilt;
        std::string err;
        if (!vsl::ext::ue_asset::rebuild_package_from_model(m, rebuilt, err, base_ptr)) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }
        vsl::ext::ue_asset::AtomicWriteOptions write_opts;
        write_opts.history_dir = history_dir;
        write_opts.max_history_per_asset = history_keep;
        if (!write_bytes(out_path, vsl::ext::ue_asset::write_package(rebuilt), write_opts)) return 1;
        return 0;
    }

    if (cmd == "patch" && pos.size() == 2 && !out_path.empty()) {
        std::vector<vsl::u8> orig_bytes, patch_bytes;
        if (!read_bytes(pos[0], orig_bytes) || !read_bytes(pos[1], patch_bytes)) {
            std::cerr << "error: cannot open input files\n";
            return 1;
        }
        vsl::ext::ue_asset::PackageData orig_pkg;
        std::string err;
        if (!vsl::ext::ue_asset::read_package(orig_bytes, orig_pkg, err, read_opts)) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }
        vsl::Model base_m = vsl::ext::ue_asset::export_serialization_model(
            orig_pkg, pkg_path.empty() ? "/game/asset" : pkg_path);
        vsl::Patch delta = vsl::wire::decode_patch(patch_bytes);
        vsl::Model patched_m = vsl::apply_patch(base_m, delta);
        vsl::ext::ue_asset::PackageData patched_pkg;
        if (!vsl::ext::ue_asset::rebuild_package_from_model(patched_m, patched_pkg, err, &orig_pkg)) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }
        vsl::ext::ue_asset::AtomicWriteOptions write_opts;
        write_opts.history_dir = history_dir;
        write_opts.max_history_per_asset = history_keep;
        if (!write_bytes(out_path, vsl::ext::ue_asset::write_package(patched_pkg), write_opts)) return 1;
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
                const vsl::Model back = vsl::wire::decode(bin);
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
