# verySL Extension: `ue_asset` (UE Asset & Declarative Codec Layer)

Optional upper-layer extension module built strictly **on top of** `verySL` L0–L5 (`vsl_host`, `vsl_rules`, `vsl_sema`, `vsl_profile`, `vsl_wire`, `vsl_text`, `vsl_model`).
`verySL` core remains 100% domain-agnostic; all Unreal Engine package layout, version tables, and declarative binary codec schemas live here.

## Applying an asset plan

`vsl-ue apply-offline <steps.vsl|steps.vslb> --base <original.uasset> --out <new.uasset>` writes a separate binary package without invoking Unreal. The plan targets an existing standalone `/Game/` editor asset. Use [the walkthrough and support matrix](docs/asset-plans.md) for [string table examples](examples/string-table/edit.vsl), [content-addressed baselines](docs/baseline.md), [validated import additions](docs/offline-imports.md) and [opt-in texture relocation](docs/verified-bulk.md). Creating a package or compiling a Blueprint requires the separate editor path.

[Codec atoms](docs/codec-atoms.md) compose reusable binary layouts across files. `NativeSet` can select a member by map key, record member and array index on a `CodecField` explicitly marked `PlanWritable = true`. The [example override](examples/string-table/overrides/table.vsl) references the built-in atoms; the [plan](examples/string-table/native.vsl) changes one value without listing every row.

## Offline reading of editor packages

[UE Asset Bridge — current capabilities, constraints, validation and roadmap](docs/ue-asset-bridge.md)

[Measured offline coverage](docs/offline-coverage.md) · [Types and export classes](docs/offline-coverage-types.csv) · [Property and layout signatures](docs/offline-coverage-fields.csv)

Use [project dependency queries](../README.md#项目依赖查询) for forward and reverse lookups, cross-package cycles and inheritance. The C++ entry points are [AssetIndex, AssetGraph and ClassOracle](include/vsl/ext/ue_asset/asset_index.hpp).

```sh
build/extensions/ue_asset/vsl-ue scan "$UE_CONTENT"
build/extensions/ue_asset/vsl-ue export "$UE_ASSET" --codecs ue/VerySL/ue_asset/profiles/built-in/serialization/codecs --codecs "$PROJECT_READERS" --out Example.vsl
```

`export` writes [named objects, inheritance, properties and graph connections](docs/ue-asset-representation-architecture.md). With `using /Script/Engine`, `BP_Example_C : Actor` derives a class, `Default__BP_Example_C : BP_Example_C` instantiates it, and `OtherDesk : Desk` inherits from an object. A shadowed or ambiguous reference keeps its full path or an explicit scope such as `./Room_C`.

When a prototype does not identify the instance's class, `#[{ Class = MaterialInstanceConstant }]` gives its UE type. On a class declaration such as `BP_Example_C : Actor`, `#[{ MetaClass = BlueprintGeneratedClass }]` gives the type of the class object. Neither annotation changes the meaning of a property with the same name in the body.

For stable diffs, `asset` and `resolved` list each used `using` once, sorted by package path, and sort top-level objects by their original UE names. Both use case-sensitive UTF-8 byte order before quoting. Nested objects, arrays, pins and connections keep their order. `using` does not replace the original import table. Keep these declarations intact when editing a bound export.

`scan` visits `.uasset` and `.umap`. `SavedBy` reports the version recorded in each package. Use `export --view package` for the original package tables and compatibility version. Missing records stay unknown. Neither record authenticates a build. These commands need no editor, engine source or reflection dump.

All bundled declarations live under `profiles/built-in/`. Keep the host root at `profiles/`. Scans and decoded exports use built-in codecs by default. Explicit `--codecs` arguments supply the entire additions layer: include the built-in directory as well if required. Use UE object paths such as `/Script/Engine.DataTable` directly, including in registry lookups. `built-in` has no meaning in UE paths.

`--fork-codecs` and `--override-codecs` replace existing layouts by full target path, in that order. Each layer rejects duplicate targets. CLI and host load sorted directory trees as one transaction. See [layer setup and migration](docs/ue-asset-bridge.md#布局扩展与替换).

The standalone loader defaults to `/ue/bootstrap/codec` in codec type slots. With other imports, use `/ue/bootstrap/codec/CodecAtom`, `/ue/bootstrap/codec/CodecSchema` and `/ue/bootstrap/codec/CodecField`. Qualify locally shadowed types as well. `Wire` accepts `.NameProperty` or `/ue/bootstrap/codec/CodecWire.NameProperty`. See [scope rules and a mixed-package example](docs/ue-asset-bridge.md#ue-命名空间与作用域).

```vsl
package /plugin/readers
ItemTail : CodecSchema {
    TargetClass = "/Script/Example.Item"
    Prefix = "UObjectGuid"
    Labels : CodecField {
        Wire = .MapProperty
        Key { Wire = .NameProperty }
        Value { Wire = .StrProperty }
    }
    Revision : CodecField { Wire = .IntProperty, When { MinUE5 = 1012 } }
}
```

* Dispatch starts after the tagged properties. Prefer the full import path; a registered short name is a fallback. Local class exports use their object name. With a matching `--bootstrap` snapshot the registry can walk the class hierarchy. Set `ExactClassOnly = true` to forbid reusing a layout on subclasses.
* `Prefix` defaults to `UObjectGuid` (32-bit presence flag and optional 16 bytes). Use `None` when the payload starts immediately. Direct `decode_tail` always receives the payload without the prefix.
* `.MapProperty` uses `Key` and `Value`. `.ArrayProperty` uses `Element`. Both use a 32-bit count and support up to eight container levels. Keys must be scalar. Package reads validate package indices and resolve name indices. See [the metadata reader](profiles/built-in/serialization/codecs/metadata.vsl). Hosts may register `.Custom` field readers through `CodecRegistry::register_custom_hook`.
* Default `export` includes tagged properties and, after a complete layout match, visible native fields directly on the object. Structured `decode_vsl` hooks are visible; raw string hooks and opaque byte fields are omitted. In C++, `export_package_to_model` gives the unbound object model, `export_package_tables` the tables, and `SerializationContext` retains original bytes and diagnostics separately. Use `export_ue_edit_model` with `PackageEditView::Asset` for a model bound to its source.
* `export --view diagnostic` shows `DecodedTail`, `RawHex` and errors. Neither this diagnostic nor `--view package` is a save format. `scan` distinguishes empty and GUID-only tails from unregistered, rejected and decoded payloads. Its fixed-width count is not a write permission. `inspect --bootstrap` can expose legacy values recovered from reflection as read-only.
* Keep class ancestry, defaults and graph projections separate from byte layout. Do not substitute guessed defaults for absent properties.

## Viewing inherited values

```sh
build/extensions/ue_asset/vsl-ue export "$UE_ASSET" --view resolved --mount /Game=Content
```

The default export contains only saved values. `--view resolved` also shows values inherited from known defaults and prototypes. It reads the current package only, unless you supply `--mount /Root=Content` for each dependency root. Use `--pkg` to set the source package name explicitly. Missing dependencies leave references intact; warnings go to stderr. This view has no source binding and cannot be rebuilt or patched.

In C++, pass the source and the dependency models to `resolve_asset(source, dependencies, result, error)`. `result.model` contains the read-only projection, `result.inherited_from` maps inherited fields to their original paths, and `result.diagnostics` records missing or ambiguous relationships. The input models are unchanged.

## Editing an existing package

Use a [matching reflection bundle](docs/bootstrap.md), including the declarations for your target and its dependencies. Keep the original package unchanged, and use an isolated output directory. The example assumes a `.uasset` input; use `.umap` outputs for a map.

```sh
tool=build/extensions/ue_asset/vsl-ue
mkdir -p build/offline
"$tool" export "$UE_ASSET" --bootstrap "$UE_BOOTSTRAP" --out build/offline/base.vsl
cp build/offline/base.vsl build/offline/changed.vsl
# Edit an existing supported value in changed.vsl, then run:
"$tool" rebuild build/offline/changed.vsl --base "$UE_ASSET" --bootstrap "$UE_BOOTSTRAP" --out build/offline/rebuilt.uasset
build/vsl diff build/offline/base.vsl build/offline/changed.vsl --out build/offline/delta.vsld
"$tool" patch "$UE_ASSET" build/offline/delta.vsld --bootstrap "$UE_BOOTSTRAP" --out build/offline/patched.uasset
```

Match `--pkg`, `--bootstrap`, `--codecs` and their override layers across export, rebuild and patch. `rebuild` reads the mode from the model. `export` and `patch` both default to `--view asset`. Preserve object names, type annotations, scope and connections. Re-export old models and regenerate their deltas from the source package; there is no fallback to earlier spelling or ordering.

Use `--view fields` on both commands to work with `Properties` and `NativeFields`. Use `--view raw` on both for decodable fixed-width values in `TailHex`; this mode cannot change headers, native tails or opaque bytes.

All three modes bind to the full source package via `SourceBlake3`. [The writer](src/write/package_edit.cpp) checks the base, applies supported edits to existing exports and compares the re-read projection with the requested model. Stale bases, unsupported structural changes and unconsumed edits fail. No changes return the original bytes. This is not a package creator, version converter or general graph compiler.

For one field, use `patch-prop --export <zero-based-index|unique-name> --prop <path> --type <kind> --value <value>` with an input package and `--out`. `--ordinal` selects a zero-based top-level tag, not a static `--array-index` or dynamic array element. `--type vsl` accepts a structured value; request supported structural edits with `--allow-container-changes`. `--type layout` requires `--bootstrap` and a matching native CoreUObject struct. Use `add-prop` with reflection for supported declared scalars and `rm-prop` for a unique, removable tag. Layout selectors, skipped values and incomplete projections are not general deletion targets.

`--type obj` uses a signed **package index**, not the zero-based `--export` selector: zero requests a clear, a negative index selects an import and a positive index selects an export. Non-null assignments require compatible declarations and package entries. For nested references, use the complete typed value and matching reflection. [Path writes and undo](docs/offline-path-writes.md) distinguish ordinary assignments, dependent edits, explicit table preparation and removal of empty caches. Type compatibility does not validate the entire dependency graph.

Property commands can stage `--dirty-manifest` with the output and archive the previous package via `--history-dir`. Use distinct paths and a single writer. Writes check the source layout, saved hash when present and local payload headers. Growth may be refused because another export in the package uses an absolute bulk offset. External and virtualized payloads are not local buffers; the writer will not substitute a referenced payload ID. Reopen and resave candidate packages with the matching editor before adopting them.

## Architecture
- The extension keeps `profiles/built-in/bootstrap/` in a private type index. Use `UeAssetExtension::bootstrap_profile()` to inspect it. Business nodes remain in the host profile. See [bootstrap isolation and migration](docs/ue-asset-bridge.md#bootstrap-与业务隔离).
- [Asset representation](docs/ue-asset-representation-architecture.md) covers object names, types, prototypes and references. Call `lower_asset_inheritance` before local profile and overlay analysis; the conversion does not load external packages or modify the editable model.
- `vsl-ue` is an optional developer CLI built when `VSL_BUILD_EXTENSIONS=ON` (not part of the core `verySL` `install()` target list).
- `profiles/built-in/bootstrap/ue_base.vsl` — UE package types and decorators (`#[PackageMeta]`, `#[Export]`, `#[Prop]`, `#[RawTail]`).
- `profiles/built-in/serialization/versions/ue_custom_versions.vsl` — Well-known Unreal Engine `FCustomVersion` GUID constants (canonical A-B-C-D 32-hex).
- `profiles/built-in/bootstrap/ue_codec.vsl` — Declarative types for `CodecAtom`, `CodecSchema`, `CodecField`, `CodecLayout`, `CodecWire` and `CodecGuard`. The registry checks cross-field constraints at load time.
- `profiles/built-in/serialization/codecs/*.vsl` — Example asset tail layouts. New combinations of supported primitives require only a schema. Validate each layout against representative assets.
- `include/vsl/ext/ue_asset/custom_versions.hpp` — `ECustomVersionSerializationFormat` (`Enums`/`Guids`/`Optimized`), on-disk 4×LE `FGuid` ↔ canonical hex conversion, and well-known UE CustomVersion registry.
- `include/vsl/ext/ue_asset/package.hpp` — Real UE 4.x / 5.x `.uasset` package container (`FPackageFileSummary` for `LegacyFileVersion` `-2..-9`, `CustomVersionContainer`, `SoftObjectPaths`, UTF-16LE `NameMap`, `ImportMap`, `ExportMap`, lossless `#[RawTail]` fallback) ↔ L0 `vsl::Model`.
- `include/vsl/ext/ue_asset/tagged_props.hpp` — Unified Tagged Properties decoder supporting both legacy UE4/UE5.0–5.3 (`UE5Ver < 1012`) `FPropertyTag` (with pre-LWC float structs) and modern UE5.4+ (`UE5Ver >= 1012`) `FPropertyTypeName`.
- `include/vsl/ext/ue_asset/codec_runtime.hpp` — Schema-driven codecs with `When` guards for versions and flags. Read-only layouts can exceed the encoder's capabilities.

## Dual-Track Verification (Official UE & UE 5.8.4 Source)
- **Track A (Standalone, Engine-Free)**:
  - Extract UE 5.8.4 `ObjectVersion.h` enum constants into `.vsl`.
  - Run `test_ue_asset` for byte-exact package + schema-driven codec roundtrip and `VSLD` incremental patch re-encoding.
- **Track B (Official UE / 5.8.4 Editor)**:
  - [Plan verification](../tools/tests/test_editor_apply.py) checks engine-free outputs in separate editor processes **without resaving**, then exercises editor staging and publication.
  - [Editor roundtrip](../tools/tests/test_editor_roundtrip.py) creates new temporary projects with controls, applies field and model edits, resaves in Unreal, then verifies in a separate process. See [commands and limitations](docs/offline-coverage.md).
