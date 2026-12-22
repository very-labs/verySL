# verySL Extension: `ue_asset` (UE Asset & Declarative Codec Layer)

Optional upper-layer extension module built strictly **on top of** `verySL` L0–L5 (`vsl_host`, `vsl_rules`, `vsl_sema`, `vsl_profile`, `vsl_wire`, `vsl_text`, `vsl_model`).
`verySL` core remains 100% domain-agnostic; all Unreal Engine package layout, version tables, and declarative binary codec schemas live here.

## Offline reading of editor packages

[UE Asset Bridge — current capabilities, constraints, validation and roadmap](docs/ue-asset-bridge.md)

Use [project dependency queries](../README.md#项目依赖查询) for forward and reverse lookups, cross-package cycles and inheritance. The C++ entry points are [AssetIndex, AssetGraph and ClassOracle](include/vsl/ext/ue_asset/asset_index.hpp).

```sh
build/extensions/ue_asset/vsl-ue scan "$UE_CONTENT" --codecs ue/VerySL/ue_asset/profiles/built-in/serialization/codecs
build/extensions/ue_asset/vsl-ue export "$UE_ASSET" --codecs ue/VerySL/ue_asset/profiles/built-in/serialization/codecs --codecs "$PROJECT_READERS" --out Example.vsl
```

`scan` visits `.uasset` and `.umap`. `SavedBy` reports the version recorded in each package. Missing records stay unknown. Export also includes the compatibility version when present. Neither record authenticates a build. These commands need no editor, engine source or reflection dump.

All bundled declarations live under `profiles/built-in/`. Keep the host root at `profiles/`. For CLI scans, point `--codecs` at `profiles/built-in/serialization/codecs/` and repeat it for new project readers. Use UE object paths such as `/Script/Engine.DataTable` directly, including in registry lookups. `built-in` has no meaning in UE paths.

`--fork-codecs` and `--override-codecs` replace existing layouts by full target path, in that order. Each layer rejects duplicate targets. CLI and host load sorted directory trees as one transaction. See [layer setup and migration](docs/ue-asset-bridge.md#布局扩展与替换).

The standalone loader defaults to `/ue/bootstrap/codec` in codec type slots. With other imports, use `/ue/bootstrap/codec/CodecSchema` and `/ue/bootstrap/codec/CodecField`. Qualify locally shadowed types as well. `Wire` accepts `.NameProperty` or `/ue/bootstrap/codec/CodecWire.NameProperty`. See [scope rules and a mixed-package example](docs/ue-asset-bridge.md#ue-命名空间与作用域).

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

* Dispatch starts after the tagged properties. Imported classes try their immediate package and class first, then the short class name. Local class exports use their object name. No inherited serializer is inferred.
* `Prefix` defaults to `UObjectGuid` (32-bit presence flag and optional 16 bytes). Use `None` when the payload starts immediately. Direct `decode_tail` always receives the payload without the prefix.
* `.MapProperty` uses `Key` and `Value`. `.ArrayProperty` uses `Element`. Both use a 32-bit count and support up to eight container levels. Keys must be scalar. Package reads validate package indices and resolve name indices. See [the metadata reader](profiles/built-in/serialization/codecs/metadata.vsl). Hosts may register `.Custom` field readers through `CodecRegistry::register_custom_hook`.
* Default `export` decodes tagged properties and exposes `NativeFields` only after a complete match. Opaque byte fields and custom hook output remain private. Pass a `SerializationContext` to `export_package_to_model` to retain diagnostics and original export bytes separately.
* For binary patches, use `export --serialization-view` without readers or `--decode-props` to retain `TailHex`. For diagnostics, combine `--serialization-view` with `--codecs` to inspect `DecodedTail`, `RawHex` and failures. Asset and diagnostic views do not support reconstructing edited native fields. The scan counts only nonempty tails after successful property reads. Full byte consumption alone cannot verify field semantics.
* Keep class ancestry, missing defaults and higher-level graph projections separate from byte layout. A future resolver can supply project-specific knowledge with an explicit unknown result. Do not substitute guessed defaults for absent properties.

## Architecture
- The extension keeps `profiles/built-in/bootstrap/` in a private type index. Use `UeAssetExtension::bootstrap_profile()` to inspect it. Business nodes remain in the host profile. See [bootstrap isolation and migration](docs/ue-asset-bridge.md#bootstrap-与业务隔离).
- Design Blueprint: [docs/ue-asset-representation-architecture.md](docs/ue-asset-representation-architecture.md) — Unified 6-category UE asset representation architecture (`ClassOracle`, 6 Projectors, 3-decorator `MountRec` protocol, and 3-level baseline delta writeback).
- `vsl-ue` is an optional developer CLI built when `VSL_BUILD_EXTENSIONS=ON` (not part of the core `verySL` `install()` target list).
- `profiles/built-in/bootstrap/ue_base.vsl` — UE base Types, Decorators (`#[PackageMeta]`, `#[Export]`, `#[RawTail]`, `#[Version]`), Traits.
- `profiles/built-in/serialization/versions/ue_custom_versions.vsl` — Well-known Unreal Engine `FCustomVersion` GUID constants (canonical A-B-C-D 32-hex).
- `profiles/built-in/bootstrap/ue_codec.vsl` — Declarative types for `CodecSchema`, `CodecField`, `CodecLayout`, `CodecWire` and `CodecGuard`. The registry checks cross-field constraints at load time.
- `profiles/built-in/serialization/codecs/*.vsl` — Example asset tail layouts. New combinations of supported primitives require only a schema. Validate each layout against representative assets.
- `include/vsl/ext/ue_asset/custom_versions.hpp` — `ECustomVersionSerializationFormat` (`Enums`/`Guids`/`Optimized`), on-disk 4×LE `FGuid` ↔ canonical hex conversion, and well-known UE CustomVersion registry.
- `include/vsl/ext/ue_asset/package.hpp` — Real UE 4.x / 5.x `.uasset` package container (`FPackageFileSummary` for `LegacyFileVersion` `-2..-9`, `CustomVersionContainer`, `SoftObjectPaths`, UTF-16LE `NameMap`, `ImportMap`, `ExportMap`, lossless `#[RawTail]` fallback) ↔ L0 `vsl::Model`.
- `include/vsl/ext/ue_asset/tagged_props.hpp` — Unified Tagged Properties decoder supporting both legacy UE4/UE5.0–5.3 (`UE5Ver < 1012`) `FPropertyTag` (with pre-LWC float structs) and modern UE5.4+ (`UE5Ver >= 1012`) `FPropertyTypeName`.
- `include/vsl/ext/ue_asset/codec_runtime.hpp` — Schema-driven codecs with `CustomVer`/`HasCustomVer` gating. Read-only layouts can exceed the encoder's capabilities.

## Dual-Track Verification (Official UE & UE 5.8.4 Source)
- **Track A (Standalone, Engine-Free)**:
  - Extract UE 5.8.4 `ObjectVersion.h` enum constants into `.vsl`.
  - Run `test_ue_asset` for byte-exact package + schema-driven codec roundtrip and `VSLD` incremental patch re-encoding.
- **Track B (Official UE / 5.8.4 Editor)**:
  - Point `PackageReader` at real `.uasset` files → export `.vsl` / `.vslb` → edit with `vsl lsp` / VSCode → incrementally re-encode modified exports → verify in Editor.
