#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"
#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
namespace {
namespace fs = std::filesystem;
std::string utf8(const fs::path &file) {
  auto s = file.generic_u8string();
  return {s.begin(), s.end()};
}
bool valid_package(const std::string &name) {
  return name.size() > 1 && name.front() == '/' && name.back() != '/' &&
         name.find_first_of(".:\\\r\n\t") == std::string::npos &&
         name.find("//") == std::string::npos;
}
std::string root_of(const std::string &name) {
  return name.substr(0, name.find('/', 1));
}
} // namespace
std::string asset_object_path(const PackageData &p, i32 ref,
                              const std::string &package) {
  if (!ref) return {};
  std::vector<const std::string *> names;
  std::string path = package;
  while (ref) {
    if (names.size() >= 256)
      return {};
    if (ref < 0) {
      auto n = static_cast<u32>(-(ref + 1));
      if (n >= p.imports.size())
        return {};
      auto &item = p.imports[n];
      if (!item.outer_index && item.object_name.starts_with('/')) {
        path = item.object_name;
        break;
      }
      if (!item.outer_index) {
        if (!item.package_name.starts_with('/'))
          return {};
        path = item.package_name;
      }
      names.push_back(&item.object_name);
      ref = item.outer_index;
    } else {
      auto n = static_cast<u32>(ref - 1);
      if (n >= p.exports.size())
        return {};
      names.push_back(&p.exports[n].object_name);
      ref = p.exports[n].outer_index;
    }
  }
  if (!path.empty() && !valid_package(path))
    return {};
  for (std::size_t i = 0; i < names.size(); ++i) {
    const auto &name = *names[names.size() - 1 - i];
    if (name.empty() || name.find_first_of(".:/\\") != std::string::npos)
      return {};
    if (!path.empty()) path += i == 1 ? ':' : '.';
    path += name;
  }
  return path;
}
namespace {
i32 read_ref(std::span<const u8> bytes) {
  return std::bit_cast<i32>(u32(bytes[0]) | u32(bytes[1]) << 8 |
                            u32(bytes[2]) << 16 | u32(bytes[3]) << 24);
}
std::string variable_name(const PackageData &p, const TaggedProperty &field) {
  if (field.type_display != "NameProperty" || field.raw_value.size() != 8) return {};
  const auto id = read_ref(field.raw_value);
  const auto suffix = read_ref(std::span(field.raw_value).subspan(4));
  if (id < 0 || std::size_t(id) >= p.names.size() || suffix < 0 || p.names[id] == "None") return {};
  return p.names[id] + (suffix ? "_" + std::to_string(suffix - 1) : "");
}
}
std::optional<AssetRecord::Declaration> AssetRecord::declaration(const PackageData &p, const std::string &cls) {
  if (cls == "/Script/CoreUObject.Class" ||
      cls == "/Script/Engine.BlueprintGeneratedClass" ||
      cls == "/Script/UMG.WidgetBlueprintGeneratedClass" ||
      cls == "/Script/Engine.AnimBlueprintGeneratedClass" ||
      cls == "/Script/DisplayCluster.DisplayClusterBlueprintGeneratedClass" ||
      (p.reflection && p.reflection->is_a(cls, "/Script/CoreUObject.Class")))
    return Declaration::Class;
  if (cls == "/Script/CoreUObject.ScriptStruct" || cls == "/Script/Engine.UserDefinedStruct" ||
      cls == "/Script/CoreUObject.UserDefinedStruct" ||
      (p.reflection && p.reflection->is_a(cls, "/Script/CoreUObject.ScriptStruct")))
    return Declaration::Struct;
  return {};
}
namespace {
using Declaration = AssetRecord::Declaration;
bool compatible_parent(const PackageData &p, i32 ref, Declaration kind) {
  std::string cls;
  if (ref > 0) {
    const auto pos = static_cast<u32>(ref - 1);
    if (pos >= p.exports.size()) return false;
    const auto &parent = p.exports[pos];
    if (parent.object_flags & 0x10u) return false;
    if (!parent.class_index) return kind == Declaration::Class;
    cls = asset_object_path(p, parent.class_index);
  } else {
    const auto pos = static_cast<u32>(-(ref + 1));
    if (pos >= p.imports.size()) return false;
    const auto &parent = p.imports[pos];
    cls = (parent.class_package.empty() ? "/Script/CoreUObject" : parent.class_package) +
          "." + parent.class_name;
  }
  return cls == "/Script/CoreUObject.ObjectRedirector" || AssetRecord::declaration(p, cls) == kind;
}
AssetRecord extract(const std::string &package, const PackageData &p) {
  AssetRecord record;
  std::map<std::string, i32> active_scripts;
  std::map<i32, std::vector<i32>> script_nodes;
  std::map<i32, std::string> components;
  auto path = [&](i32 ref) {
    return asset_object_path(p, ref, package);
  };
  for (std::size_t i = 0; i < p.imports.size(); ++i)
    record.references.push_back({package, path(-1 - static_cast<i32>(i)),
                                 "ImportMap[" + std::to_string(i) + "]",
                                 ReferenceKind::Import});
  for (std::size_t i = 0; i < p.soft_object_paths.size(); ++i) {
    auto &soft = p.soft_object_paths[i];
    if (!soft.empty() && soft != "None")
      record.references.push_back({package, soft,
                                   "SoftObjectPaths[" + std::to_string(i) + "]",
                                   ReferenceKind::Soft});
  }
  for (std::size_t i = 0; i < p.exports.size(); ++i) {
    auto &e = p.exports[i];
    auto source = path(static_cast<i32>(i + 1));
    if (source.empty() || !record.objects.insert(source).second)
      throw std::runtime_error(package +
                               ": invalid or duplicate export path at " +
                               std::to_string(i));
    auto add = [&](i32 ref, ReferenceKind kind, const std::string &field) {
      if (ref)
        record.references.push_back({source, path(ref), field, kind});
    };
    add(e.class_index, ReferenceKind::Class, "ClassIndex");
    add(e.super_index, ReferenceKind::Super, "SuperIndex");
    add(e.outer_index, ReferenceKind::Outer, "OuterIndex");
    add(e.template_index, ReferenceKind::Template, "TemplateIndex");
    const auto cls = path(e.class_index);
    if (auto kind = e.class_index ? AssetRecord::declaration(p, cls) : Declaration::Class;
        kind && !(e.object_flags & 0x10u)) {
      record.declarations.emplace(source, *kind);
      if (e.super_index && compatible_parent(p, e.super_index, *kind))
        record.parents.emplace(source, path(e.super_index));
    }
    if (cls == "/Script/CoreUObject.Function" && e.outer_index > 0)
      record.functions[path(e.outer_index)].insert(e.object_name);
    const bool redirect = cls == "/Script/CoreUObject.ObjectRedirector";
    if (redirect)
      record.redirects[source] = {};
    if (e.raw_tail.empty())
      continue;
    std::span<const u8> remaining;
    TaggedPropertyBlock block;
    std::string error;
    if (!read_export_properties(p, e, e.raw_tail, block, remaining, error)) {
      ++record.unread_properties;
      continue;
    }
    const auto ref = static_cast<i32>(i + 1);
    if (cls == "/Script/Engine.SCS_Node") {
      for (const auto &field : block.props)
        if (field.name == "InternalVariableName") components[ref] = variable_name(p, field);
    } else if (cls == "/Script/Engine.SimpleConstructionScript") {
      auto &nodes = script_nodes[ref];
      for (const auto &field : block.props) {
        if (field.name != "AllNodes" || field.type_display != "ArrayProperty(ObjectProperty)") continue;
        std::span<const u8> data = field.raw_value;
        if (data.size() < 4 || data.size() % 4 || read_ref(data) < 0 ||
            std::size_t(read_ref(data)) != data.size() / 4 - 1) continue;
        for (std::size_t j = 4; j < data.size(); j += 4) nodes.push_back(read_ref(data.subspan(j)));
      }
    }
    if ((cls.ends_with("Blueprint") || e.outer_index == 0) && !(e.object_flags & 0x10u)) {
      std::string generated;
      const TaggedProperty *variables = nullptr;
      for (const auto &prop : block.props) {
        if (prop.name == "GeneratedClass" && prop.raw_value.size() == 4 &&
            (prop.type_display == "ClassProperty" ||
             prop.type_display == "ObjectProperty"))
          generated = path(read_ref(prop.raw_value));
        if (prop.name == "NewVariables")
          variables = &prop;
      }
      if (!generated.empty()) {
        record.generated_classes.emplace(static_cast<i32>(i + 1), generated);
        std::vector<TaggedPropertyBlock> rows;
        if (variables && !decode_struct_array(p, *variables, rows)) {
          record.incomplete_variables.insert(generated);
          ++record.unread_properties;
        }
        for (const auto &row : rows) {
          std::string name;
          for (const auto &field : row.props)
            if (field.name == "VarName") name = variable_name(p, field);
          if (name.empty()) record.incomplete_variables.insert(generated);
          else record.variables[generated].insert(name);
        }
      }
    }
    for (auto &prop : block.props) {
      const auto &type = prop.type_display;
      if (prop.name == "SimpleConstructionScript" && type == "ObjectProperty" && prop.raw_value.size() == 4) {
        const auto script = read_ref(prop.raw_value);
        if (script) active_scripts[source] = script;
      }
      if ((type == "ObjectProperty" || type == "ClassProperty" ||
           type == "WeakObjectProperty" || type == "InterfaceProperty") &&
          prop.raw_value.size() == 4)
        add(read_ref(prop.raw_value),
            type == "WeakObjectProperty" ? ReferenceKind::Weak
                                         : ReferenceKind::Hard,
            prop.name);
      if (type == "ArrayProperty(ObjectProperty)" &&
          prop.raw_value.size() >= 4) {
        std::span<const u8> data = prop.raw_value;
        auto n = read_ref(data);
        if (n < 0 || (data.size() - 4) % 4 != 0 ||
            std::size_t(n) != (data.size() - 4) / 4)
          continue;
        for (i32 j = 0; j < n; ++j)
          add(read_ref(data.subspan((std::size_t(j) + 1) * 4)),
              ReferenceKind::Hard, prop.name + "[" + std::to_string(j) + "]");
      }
    }
    if (redirect && remaining.size() >= 8) {
      auto guid = read_ref(remaining);
      if (!((guid == 0 && remaining.size() == 8) ||
            (guid == 1 && remaining.size() == 24)))
        continue;
      auto dest = read_ref(remaining.last(4));
      record.redirects[source] = path(dest);
      add(dest, ReferenceKind::Redirect, "DestinationObject");
    }
  }
  for (const auto &[bp, generated] : record.generated_classes) {
    auto active = active_scripts.find(generated);
    if (active == active_scripts.end()) active = active_scripts.find(path(bp));
    if (active == active_scripts.end()) continue;
    const auto script = active->second;
    auto nodes = script_nodes.find(script);
    if (nodes == script_nodes.end() || path(p.exports[script - 1].outer_index) != generated) {
      record.incomplete_variables.insert(generated);
      continue;
    }
    for (auto node : nodes->second) {
      auto name = components.find(node);
      if (name == components.end() || name->second.empty() || p.exports[node - 1].outer_index != script)
        record.incomplete_variables.insert(generated);
      else record.variables[generated].insert(name->second);
    }
  }
  return record;
}
} // namespace

std::string AssetIndex::package_of(const std::string &path) {
  return path.substr(0, path.find_first_of(".:"));
}
const AssetRecord *AssetIndex::find(const std::string &package) const {
  auto it = entries_.find(package);
  return it == entries_.end() ? nullptr : it->second.record.get();
}
void AssetIndex::put(const std::string &package, const PackageData &data) {
  if (!valid_package(package) || root_of(package) == package)
    throw std::invalid_argument("invalid package path");
  Entry entry;
  entry.record = std::make_shared<AssetRecord>(extract(package, data));
  install(package, std::move(entry));
}
std::string AssetIndex::owner(const std::string &path) const {
  auto it = external_.find(path);
  return it == external_.end() ? package_of(path) : it->second;
}
void AssetIndex::install(const std::string &package, Entry entry) {
  for (const auto &path : entry.record->objects) {
    auto other = owner(path);
    auto old = find(other);
    if (other != package && old && old->objects.contains(path))
      throw std::runtime_error("duplicate object: " + path);
  }
  erase(package);
  for (const auto &path : entry.record->objects)
    if (package_of(path) != package)
      external_.emplace(path, package);
  entries_.emplace(package, std::move(entry));
  roots_.insert(root_of(package));
}
void AssetIndex::erase(const std::string &package) {
  if (auto record = find(package))
    for (const auto &path : record->objects)
      external_.erase(path);
  entries_.erase(package);
}

std::string AssetIndex::mounted_package(const fs::path &file) const {
  auto absolute = fs::canonical(file);
  std::string result;
  for (const auto &[name, entry] : entries_)
    if (entry.file == absolute) {
      if (!result.empty())
        throw std::runtime_error("asset appears under multiple mounts");
      result = name;
    }
  return result;
}

AssetStats AssetIndex::stats() const {
  AssetStats out;
  for (const auto &[name, entry] : entries_) {
    const auto &record = *entry.record;
    out.objects += record.objects.size();
    out.references += record.references.size();
    out.unread_properties += record.unread_properties;
    out.redirects += record.redirects.size();
    for (const auto &[source, target] : record.redirects)
      if (!target.empty())
        ++out.decoded_redirects;
  }
  return out;
}

RefreshResult AssetIndex::refresh(const std::vector<AssetMount> &mounts,
                                  bool force) {
  return scan(mounts, force, nullptr);
}
std::string AssetIndex::refresh_for_graph(const std::vector<AssetMount> &mounts,
                                          const fs::path &file, PackageData &data) {
  GraphInput selected{fs::canonical(file), {}, {}};
  scan(mounts, false, &selected);
  data = std::move(selected.data);
  return selected.package;
}
RefreshResult AssetIndex::scan(const std::vector<AssetMount> &mounts, bool force,
                               GraphInput *selected, const Visitor &visit) {
  AssetIndex next;
  RefreshResult result;
  for (auto &[root, content] : mounts) {
    if (!valid_package(root) || root_of(root) != root ||
        !next.roots_.insert(root).second)
      throw std::invalid_argument("invalid or duplicate mount: " + root);
    const auto dir = fs::canonical(content);
    for (auto &item : fs::recursive_directory_iterator(dir)) {
      if (item.is_symlink() || !item.is_regular_file())
        continue;
      auto file = item.path();
      if (file.extension() != ".umap" && file.extension() != ".uasset")
        continue;
      auto name =
          root + "/" + utf8(file.lexically_relative(dir).replace_extension());
      if (next.find(name))
        throw std::runtime_error("duplicate package: " + name);
      auto time = item.last_write_time();
      auto size = item.file_size();
      auto old = entries_.find(name);
      const bool capture = selected && selected->file == file;
      if (capture && !selected->package.empty())
        throw std::runtime_error("asset appears under multiple mounts");
      if (!force && !visit && !capture && old != entries_.end() && old->second.file == file &&
          old->second.time == time && old->second.bytes == size) {
        next.install(name, old->second);
        ++result.reused;
        continue;
      }
      if (size > std::numeric_limits<std::size_t>::max() ||
          size > std::numeric_limits<std::streamsize>::max())
        throw std::runtime_error(name + ": file too large");
      PackageData pkg;
      {
        std::ifstream input(file, std::ios::binary);
        std::vector<u8> bytes(static_cast<std::size_t>(size));
        if (!input.read(reinterpret_cast<char *>(bytes.data()),
                        static_cast<std::streamsize>(size)) ||
            fs::last_write_time(file) != time || fs::file_size(file) != size)
          throw std::runtime_error(name + ": failed or unstable read");
        std::string error;
        if (!read_package(bytes, pkg, error))
          throw std::runtime_error(name + ": " + error);
      }
      next.put(name, pkg);
      if (visit) visit(name, pkg);
      if (capture) {
        selected->package = name;
        selected->data = std::move(pkg);
      }
      auto &entry = next.entries_.at(name);
      entry.file = file;
      entry.bytes = size;
      entry.time = time;
      ++result.parsed;
    }
  }
  if (selected && selected->package.empty())
    throw std::runtime_error("input asset outside mounted content");
  for (auto &[name, entry] : entries_)
    if (!next.find(name))
      ++result.removed;
  *this = std::move(next);
  return result;
}

AssetTarget AssetIndex::resolve(std::string path,
                                const BootstrapRegistry *native) const {
  std::set<std::string> seen;
  for (;;) {
    auto package = owner(path);
    if (!valid_package(package) || package == root_of(package))
      return {path, Resolution::Invalid};
    if (!seen.insert(path).second)
      return {path, Resolution::Cycle};
    auto record = find(package);
    if (!record) {
      if (native && package.starts_with("/Script/") && native->find_type(path))
        return {path, Resolution::Found};
      return {path, roots_.contains(root_of(package))
                        ? Resolution::MissingPackage
                        : Resolution::External};
    }
    if (package == path)
      return {path, Resolution::Found};
    if (!record->objects.contains(path))
      return {path, Resolution::MissingObject};
    auto redirect = record->redirects.find(path);
    if (redirect == record->redirects.end())
      return {path, Resolution::Found};
    if (redirect->second.empty())
      return {path, Resolution::Invalid};
    path = redirect->second;
  }
}
Inheritance ClassOracle::is_a(std::string type, std::string base) const {
  auto resolve_type = [&](const std::string &name) {
    auto result = index_.resolve(name, native_);
    if (native_ && result.path.starts_with("/Script/"))
      if (auto info = native_->find_type(result.path)) result.path = info->path;
    return result;
  };
  auto kind_of = [&](const std::string &path) -> std::optional<Declaration> {
    if (auto record = index_.find(index_.owner(path))) {
      auto it = record->declarations.find(path);
      if (it != record->declarations.end()) return it->second;
    } else if (native_) {
      if (auto info = native_->find_type(path)) {
        if (info->kind == "Class") return Declaration::Class;
        if (info->kind == "Struct") return Declaration::Struct;
      }
    }
    return {};
  };
  auto target = resolve_type(base);
  if (target.status == Resolution::Invalid ||
      target.status == Resolution::Cycle ||
      target.path == AssetIndex::package_of(target.path))
    return Inheritance::Unknown;
  auto kind = kind_of(target.path);
  if (target.status == Resolution::Found && !kind) return Inheritance::Unknown;
  std::set<std::string> seen;
  for (;;) {
    auto current = resolve_type(type);
    if (current.status == Resolution::Cycle ||
        current.status == Resolution::Invalid ||
        !seen.insert(current.path).second)
      return Inheritance::Unknown;
    if (current.status != Resolution::Found) {
      if (seen.size() > 1 && current.path == target.path && current.status != Resolution::MissingObject)
        return Inheritance::Yes;
      return Inheritance::Unknown;
    }
    auto current_kind = kind_of(current.path);
    if (!current_kind || (kind && kind != current_kind)) return Inheritance::Unknown;
    kind = current_kind;
    if (current.path == target.path)
      return Inheritance::Yes;
    if (auto record = index_.find(index_.owner(current.path))) {
      auto parent = record->parents.find(current.path);
      if (parent == record->parents.end())
        return Inheritance::Unknown;
      type = parent->second;
    } else {
      auto info = native_ ? native_->find_type(current.path) : nullptr;
      if (!info)
        return Inheritance::Unknown;
      if (info->super.empty())
        return Inheritance::No;
      type = info->super;
    }
  }
}
AssetGraph::AssetGraph(const AssetIndex &index) : snapshot_(index) {
  for (auto &[key, entry] : snapshot_.entries_)
    for (auto &ref : entry.record->references)
      if (!ref.target.empty())
        incoming_[snapshot_.owner(ref.target)].push_back(&ref);
}
std::vector<const AssetReference *> AssetGraph::edges(const std::string &path,
                                                      bool reverse) const {
  auto key = snapshot_.owner(path);
  std::vector<const AssetReference *> out;
  if (reverse) {
    auto it = incoming_.find(key);
    if (it != incoming_.end())
      for (auto ref : it->second)
        if (path == key || ref->target == path)
          out.push_back(ref);
  } else if (auto record = snapshot_.find(key)) {
    for (auto &ref : record->references)
      if (path == key || ref.source == path)
        out.push_back(&ref);
  }
  return out;
}
std::set<std::string> AssetGraph::closure(const std::string &package,
                                          bool reverse) const {
  auto start = snapshot_.owner(package);
  std::set<std::string> seen{start};
  std::vector<std::string> todo{start};
  while (!todo.empty()) {
    auto here = std::move(todo.back());
    todo.pop_back();
    for (auto ref : edges(here, reverse)) {
      auto next = snapshot_.owner(reverse ? ref->source : ref->target);
      if (valid_package(next) && seen.insert(next).second)
        todo.push_back(next);
    }
  }
  seen.erase(start);
  return seen;
}
std::set<std::string>
AssetGraph::cycle_members(const std::string &package) const {
  auto forward = closure(package), backward = closure(package, true);
  std::set<std::string> result;
  std::set_intersection(forward.begin(), forward.end(), backward.begin(),
                        backward.end(), std::inserter(result, result.end()));
  if (!result.empty())
    result.insert(snapshot_.owner(package));
  return result;
}
} // namespace vsl::ext::ue_asset
