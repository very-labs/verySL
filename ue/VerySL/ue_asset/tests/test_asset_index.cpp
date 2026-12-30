#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/blueprint_analysis.hpp"
#include "vsl/ext/ue_asset/blueprint_graph.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include <algorithm>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

using namespace vsl::ext::ue_asset;
namespace fs = std::filesystem;
namespace {
void check(bool ok, const std::string &message) {
  if (!ok)
    throw std::runtime_error(message);
}
PackageData child(const std::string &name, const std::string &parent,
                  const std::string &type) {
  PackageData p;
  p.imports = {{"", "Package", 0, parent, "", false},
               {"", "Class", -1, type, "", false}};
  ExportEntry e;
  e.object_name = name;
  e.super_index = -2;
  p.exports.push_back(e);
  return p;
}
PackageData redirect(const std::string &dest, bool guid) {
  auto p = child("Old", dest, "Old");
  p.imports.push_back({"", "Package", 0, "/Script/CoreUObject", "", false});
  p.imports.push_back({"", "Class", -3, "ObjectRedirector", "", false});
  p.names = {"None"};
  auto &e = p.exports[0];
  e.class_index = -4;
  e.super_index = 0;
  e.raw_tail.resize(9 + 4 + (guid ? 16 : 0));
  e.raw_tail[9] = guid;
  e.raw_tail.insert(e.raw_tail.end(), {254, 255, 255, 255});
  return p;
}
void graph_queries() {
  AssetIndex index;
  auto a = child("A_C", "/Plugin/B", "B_C");
  a.soft_object_paths = {"/Game/Missing.X", "/Else/A.A", "/Plugin/B.Absent"};
  a.exports[0].template_index = std::numeric_limits<i32>::min();
  auto b = child("B_C", "/Script/Test", "Native");
  b.soft_object_paths = {"/Game/A.A_C"};
  index.put("/Game/A", a);
  index.put("/Plugin/B", b);
  index.put("/Plugin/A", b);
  check(index.resolve("/Game/Missing.X").status == Resolution::MissingPackage,
        "missing package");
  check(index.resolve("/Else/A.A").status == Resolution::External, "external");
  check(index.resolve("/Plugin/B.Absent").status == Resolution::MissingObject,
        "missing object");
  check(index.resolve("/Plugin/A.A_C").status == Resolution::MissingObject,
        "same basename");
  AssetGraph graph(index);
  auto refs = graph.edges("/Game/A.A_C");
  check(refs.size() == 2 && refs.front()->kind == ReferenceKind::Super &&
            refs.back()->target.empty(),
        "object edges and invalid index");
  check(graph.edges("/Plugin/B.B_C", true).size() == 2, "reverse object");
  check(graph.cycle_members("/Game/A") ==
            std::set<std::string>{"/Game/A", "/Plugin/B"},
        "cycle members");
  check(graph.closure("/Game/A").contains("/Script/Test") &&
            graph.closure("/Script/Test", true).contains("/Game/A"),
        "transitive");
  BootstrapRegistry native;
  std::string error;
  check(native.load_text(R"(package /test
Snapshot : /ue/bootstrap/reflection/UEReflection {
 Version = 3
 Redirects = [{ Kind = "Class", Old = "/Script/Test.OldRoot", New = "/Script/Test.Root" }]
 Types = [{ Path = "/Script/Test.Native", Kind = "Class", Super = "/Script/Test.Root" }
          { Path = "/Script/Test.Root", Kind = "Class", Fields = [{ Name = "Score", Kind = "IntProperty" }] }
          { Path = "/Script/Test.Row", Kind = "Struct" }
          { Path = "/Script/Test.Mode", Kind = "Enum" }]
})",
                         error),
        error);
  ClassOracle oracle(index, &native);
  check(oracle.is_a("/Script/Test.Mode", "/Script/Test.Mode") == Inheritance::Unknown &&
        oracle.is_a("/Script/Test.Row", "/Script/Test.Row") == Inheritance::Yes &&
        oracle.is_a("/Script/Test.Native", "/Script/Test.Row") == Inheritance::Unknown,
        "reflection distinguishes classes, structs and enums");
  check(oracle.is_a("/Game/Missing.X", "/Game/Missing.X") == Inheritance::Unknown &&
        oracle.is_a("/Plugin/B.Absent", "/Plugin/B.Absent") == Inheritance::Unknown,
        "absent type cannot prove its own identity");
  check(ClassOracle(index).is_a("/Plugin/B.B_C", "/Script/Test.Native") == Inheritance::Yes,
        "explicit external super");
  check(oracle.is_a("/Game/A.A_C", "/Script/Test.Root") == Inheritance::Yes,
        "native inheritance");
  check(oracle.is_a("/Game/A.A_C", "/Script/Test.OldRoot") == Inheritance::Yes,
        "redirected native base");
  check(oracle.is_a("/Game/A.A_C", "/Script/Test.Other") == Inheritance::No,
        "closed root");
  b.imports.push_back({"", "Package", 0, "/Script/CoreUObject", "", false});
  b.imports.push_back({"", "Class", -3, "Function", "", false});
  auto &fn = b.exports.emplace_back();
  fn.object_name = "Run";
  fn.class_index = -4;
  fn.outer_index = 1;
  index.put("/Plugin/B", b);
  std::vector<BlueprintGraph> graphs(1);
  auto &node = graphs.front().nodes.emplace_back();
  node.function_owner = "A_C";
  node.function_name = "Run";
  node.variable_owner = "/Game/A.A_C";
  node.variable_name = "Score";
  bind_blueprint_members(graphs, index, "/Game/A", &native);
  check(node.function_binding.status == "Blueprint" &&
            node.function_binding.owner == "/Plugin/B.B_C",
        "inherited function");
  check(node.variable_binding.status == "Native" &&
            node.variable_binding.owner == "/Script/Test.Root",
        "native field");
  node.export_index = 5;
  node.class_path = "/Script/BlueprintGraph.K2Node_CallFunction";
  BlueprintAnalysis calls;
  calls.add("/Game/A", graphs.front());
  check(calls.references(BlueprintUseKind::Call, "/Plugin/B.B_C", "Run").size() == 1 &&
        calls.references(BlueprintUseKind::Call, "/Game/A.A_C", "Run").empty(),
        "inherited call indexed under declaring class");
  node.variable_local = true;
  index.put("/Plugin/B", child("B_C", "/Game/A", "A_C"));
  bind_blueprint_members(graphs, index, "/Game/A", &native);
  check(node.variable_binding.status == "Local" &&
            node.function_binding.status == "Cycle",
        "scoped member and cycle");
  check(oracle.is_a("/Game/A.A_C", "/Script/Test.Root") == Inheritance::Unknown,
        "cyclic inheritance");
  index.erase("/Plugin/B");
  check(oracle.is_a("/Game/A.A_C", "/Plugin/B.B_C") == Inheritance::Yes &&
        oracle.is_a("/Plugin/B.B_C", "/Plugin/B.B_C") == Inheritance::Unknown,
        "explicit parent survives unmount but cannot prove its own identity");
  bind_blueprint_members(graphs, index, "/Game/A");
  check(node.function_binding.status == "MissingPackage", "stale binding");
  check(oracle.is_a("/Game/A.A_C", "/Script/Test.Root") == Inheritance::Unknown,
        "missing ancestor");
  check(graph.edges("/Plugin/B").size() > 0 &&
            AssetGraph(index).edges("/Plugin/B").empty(),
        "snapshot lifetime");
  index.put("/Game/X", redirect("/Game/Y", false));
  index.put("/Game/Y", redirect("/Game/Z", true));
  index.put("/Game/Z", child("Old", "/Script/Test", "Native"));
  auto target = index.resolve("/Game/X.Old");
  check(target.status == Resolution::Found && target.path == "/Game/Z.Old",
        "redirect chain");
  check(oracle.is_a("/Game/X.Old", "/Script/Test.Root") == Inheritance::Yes,
        "redirect to class");
  index.put("/Game/Z", redirect("/Game/X", false));
  check(index.resolve("/Game/X.Old").status == Resolution::Cycle,
        "redirect loop");
  a.exports[0].outer_index = 1;
  bool rejected = false;
  try {
    index.put("/Game/A", a);
  } catch (const std::runtime_error &) {
    rejected = true;
  }
  check(rejected && index.resolve("/Game/A.A_C").status == Resolution::Found,
        "failed put preserved old record");
}
void declaration_queries() {
  AssetIndex index;
  ClassOracle oracle(index);
  auto entry = [](const std::string &name, i32 cls, i32 parent = 0, i32 outer = 0) {
    ExportEntry e;
    e.object_name = name;
    e.class_index = cls;
    e.super_index = parent;
    e.outer_index = outer;
    return e;
  };
  PackageData base;
  base.imports = {{"", "Class", 0, "Class", "/Script/CoreUObject", false},
                  {"", "Class", 0, "Function", "/Script/CoreUObject", false},
                  {"", "Class", 0, "ScriptStruct", "/Script/CoreUObject", false}};
  base.exports = {entry("Item", -1), entry("Run", -2, 0, 1), entry("Row", -3)};
  index.put("/Plugin/Base", base);
  index.put("/Game/Base", base);
  auto p = child("Item", "/Plugin/Base", "Item");
  p.imports.push_back({"", "Class", 0, "BlueprintGeneratedClass", "/Script/Engine", false});
  p.imports.push_back({"", "Class", 0, "Function", "/Script/CoreUObject", false});
  p.imports.push_back({"", "Function", -2, "Run", "", false});
  p.imports.push_back({"", "Class", 0, "ScriptStruct", "/Script/CoreUObject", false});
  p.imports.push_back({"", "ScriptStruct", -1, "Row", "", false});
  p.imports.push_back({"", "Class", 0, "BlueprintGeneratedClass", "/Script/Other", false});
  p.exports = {entry("Item", -3, -2), entry("Run", -4, -5, 1), entry("Row", -6, -7),
               entry("Instance", 1, -2), entry("Default__Item", 1, -2),
               entry("Unknown_C", -8, -2), entry("BadClass", -3, 3), entry("BadParent", -3, 2),
               entry("BadImport", -3, -5), entry("BadRow", -3, -7)};
  p.exports[4].object_flags = 0x10u;
  index.put("/Game/Derived", p);
  const auto &record = *index.find("/Game/Derived");
  const std::string item = "/Game/Derived.Item", run = item + ":Run";
  check(oracle.is_a(item, "/Plugin/Base.Item") == Inheritance::Yes &&
        oracle.is_a(item, "/Game/Base.Item") == Inheritance::Unknown &&
        oracle.is_a(item, item) == Inheritance::Yes,
        "generated class matches only the declared package");
  check(record.functions.at(item).contains("Run") && !record.parents.contains(run) &&
        oracle.is_a(run, run) == Inheritance::Unknown &&
        oracle.is_a(run, "/Plugin/Base.Item:Run") == Inheritance::Unknown,
        "override remains a function, not an inherited type");
  AssetGraph graph(index);
  const auto incoming = graph.edges("/Plugin/Base.Item:Run", true);
  check(std::count_if(incoming.begin(), incoming.end(), [&](const AssetReference *ref) {
          return ref->source == run && ref->kind == ReferenceKind::Super && ref->field == "SuperIndex";
        }) == 1, "override dependency retains both function paths");
  for (std::string path : {"/Game/Derived.Instance", "/Game/Derived.Default__Item", "/Game/Derived.Unknown_C"})
    check(!record.parents.contains(path) && oracle.is_a(path, path) == Inheritance::Unknown &&
          oracle.is_a(path, "/Plugin/Base.Item") == Inheritance::Unknown, "not a class: " + path);
  check(oracle.is_a("/Game/Derived.Row", "/Plugin/Base.Row") == Inheritance::Yes &&
        oracle.is_a("/Game/Derived.BadClass", "/Game/Derived.Row") == Inheritance::Unknown &&
        oracle.is_a("/Game/Derived.BadClass", "/Plugin/Base.Row") == Inheritance::Unknown &&
        oracle.is_a("/Game/Derived.BadParent", run) == Inheritance::Unknown,
        "only compatible declarations participate in inheritance");
  base.exports.front().class_index = -3;
  index.put("/Plugin/Base", base);
  check(oracle.is_a(item, "/Plugin/Base.Item") == Inheritance::Unknown,
        "resolved struct contradicts imported class");
  index.put("/Plugin/Base", {});
  check(oracle.is_a(item, "/Plugin/Base.Item") == Inheritance::Unknown,
        "missing export in a mounted package");
  index.erase("/Plugin/Base");
  check(oracle.is_a(item, "/Plugin/Base.Item") == Inheritance::Yes &&
        oracle.is_a("/Game/Derived.BadImport", "/Plugin/Base.Item:Run") == Inheritance::Unknown &&
        oracle.is_a("/Game/Derived.BadRow", "/Plugin/Base.Row") == Inheritance::Unknown,
        "unloaded imports retain evidence of incompatible parent kinds");
  auto alias = redirect("/Game/Base", false);
  alias.exports[0].raw_tail.resize(13);
  alias.exports[0].raw_tail.insert(alias.exports[0].raw_tail.end(), {2, 0, 0, 0});
  alias.exports.push_back(entry("New", 0));
  index.put("/Game/Alias", alias);
  check(oracle.is_a("/Game/Alias.Old", "/Game/Alias.New") == Inheritance::Yes,
        "local redirect resolves to a declaration");
  alias.exports[1].class_index = -2;
  index.put("/Game/Alias", alias);
  check(oracle.is_a("/Game/Alias.Old", "/Game/Alias.New") == Inheritance::Unknown,
        "redirect to an instance cannot prove identity");
}
void external_object() {
  AssetIndex index;
  auto p = child("Part", "/Game/Level", "World");
  auto &e = p.exports.front();
  e.outer_index = -2;
  e.super_index = 0;
  p.names = {"None", "Owner", "ObjectProperty"};
  e.raw_tail = {0};
  auto word = [&](i32 n) {
    for (int i = 0; i < 4; ++i)
      e.raw_tail.push_back(vsl::u8(vsl::u32(n) >> (8 * i)));
  };
  for (auto n : {1, 0, 2, 0, 0, 4})
    word(n);
  e.raw_tail.push_back(0);
  for (auto n : {-2, 0, 0})
    word(n);
  std::string path = "/Game/Level.World:Part";
  index.put("/Game/External", p);
  check(index.owner(path) == "/Game/External" &&
            index.resolve(path).status == Resolution::Found,
        "external export");
  AssetGraph graph(index);
  auto refs = graph.edges(path);
  check(refs.size() == 2 && refs.back()->kind == ReferenceKind::Hard &&
            refs.back()->field == "Owner",
        "property source");
  check(graph.closure("/Game/Level", true).contains("/Game/External"),
        "external reverse closure");
  index.erase("/Game/External");
  check(index.owner(path) == "/Game/Level", "external erase");
}
struct Fixture {
  fs::path dir = fs::temp_directory_path() /
                 ("vsl-asset-" + std::to_string(std::random_device{}()));
  Fixture() { check(fs::create_directory(dir), "temp directory"); }
  ~Fixture() {
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
};
void refresh() {
  Fixture tmp;
  AssetIndex index;
  auto mounts = std::vector<AssetMount>{{"/Game", tmp.dir}};
  auto file = tmp.dir / "A.uasset";
  auto save = [&](std::string name) {
    auto bytes = write_package(child(name, "/Script/Test", "Base"));
    std::ofstream out(file, std::ios::binary);
    out.write(reinterpret_cast<const char *>(bytes.data()), bytes.size());
  };
  save("A");
  check(index.refresh(mounts).parsed == 1 && index.refresh(mounts).reused == 1,
        "incremental");
  save("Changed");
  check(index.refresh(mounts).parsed == 1 &&
            index.resolve("/Game/A.Changed").status == Resolution::Found,
        "changed");
  check(index.refresh(mounts, true).parsed == 1, "force");
  const auto time = fs::last_write_time(file);
  save("Renamed");
  fs::last_write_time(file, time);
  PackageData selected;
  check(index.refresh_for_graph(mounts, file, selected) == "/Game/A" &&
        selected.exports.at(0).object_name == "Renamed" &&
        index.resolve("/Game/A.Renamed").status == Resolution::Found,
        "selected package bypasses metadata reuse");
  auto scanned = BlueprintAnalysis::scan(mounts);
  check(scanned.uses().empty() && scanned.diagnostics().empty(), "mount scan completes cleanly");
  try {
    index.refresh_for_graph({{"/Game", tmp.dir}, {"/Other", tmp.dir}}, file, selected);
    check(false, "ambiguous input accepted");
  } catch (const std::runtime_error &e) {
    check(std::string(e.what()).find("multiple mounts") != std::string::npos && index.size() == 1,
          "ambiguous input rollback");
  }
  std::ofstream(tmp.dir / "Broken.umap") << "bad";
  bool failed = false;
  try {
    index.refresh(mounts);
  } catch (const std::runtime_error &) {
    failed = true;
  }
  check(failed && index.size() == 1 && index.find("/Game/A"), "rollback");
  fs::remove(tmp.dir / "Broken.umap");
  fs::remove(file);
  check(index.refresh(mounts).removed == 1 && !index.size(), "deleted");
}
} // namespace
int main() try {
  graph_queries();
  declaration_queries();
  external_object();
  refresh();
  return 0;
} catch (const std::exception &e) {
  std::cerr << e.what() << '\n';
  return 1;
}
