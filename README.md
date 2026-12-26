# verySL

[English](README.md) · [简体中文](README.zh-CN.md)

**verySL** (*very Structured Language*) is a minimalist, self-describing, strongly typed structural description language paired with a C11 / C++20 library suite. Rather than being "just another config format", it provides one stable foundation for configurations, node graphs, workflows, asset relationships, and runtime state—so types, references, connections, constraints, and expansions can be checked, indexed, diffed, and delivered statically.

[Core Ideas](#core-ideas) · [Use Cases](#use-cases) · [Syntax at a Glance](#syntax-at-a-glance) · [Quick Start](#quick-start) · [Choosing an Interface](#choosing-an-interface) · [Docs](docs/README.md)

## Core Ideas

- **Static-first & strongly typed**: Resolve types, references, connections, constraints, and rule expansions at build time whenever possible, exposing errors before runtime and enabling zero-parse indexed access.
- **Zero domain keywords**: The core parser only understands structure, addresses, values, and relationships. Domain semantics are supplied as data via **Schema** (shape, defaults, bounds), **Profile** (domain conventions, metadata, node/pin interpretations), and **Rules** (checks, lowering, expansion).
- **Packages & VFS**: `package /project/config` defines a logical namespace independent of physical file layout. Hosts can supply files, editor buffers, VCS objects, or read-only packs through a VFS layer, and `using /project/shared` imports another package's visible declarations.
- **Engine-agnostic & modular**: Link only what you need—from a tiny read-only `verySL::runtime` reader to the full editing, validation, LSP, online replication, and memory-sync SDK.

## Use Cases

- **Layered configuration**: Merge base, platform, environment, and temporary override layers weakest-to-strongest (`compose` / `sparse-over`), validating the result with strict Schema diagnostics (e.g. rejecting `2.5` at `/Queues/1/Size`).
- **Node graphs & workflows**: Interpret structures and directed/ordered relations as nodes, pins, and execution bodies (material graphs, behavior trees, AI workflows, low-code pipelines)—without baking node or pin keywords into the parser.
- **Offline asset & blueprint analysis**: Map complex engine assets (such as Unreal Engine blueprints/EventGraphs in `ue/VerySL`) onto verySL for headless reference tracking, dependency queries, and data-flow analysis.
- **Hot reload & incremental sync**: Validate candidate frames before atomically switching generations while keeping old frames safe for readers; share a Schema between endpoints to send compact bitmap deltas (`ChangeMask` / adaptive frames) verified by `XXH3-64` and `Ack`.
- **Remote harness & low-bandwidth control**: Drive remote debugging, parameter tuning, or automated test harnesses over `.vslb` and Schema-bound deltas with typed validation, round-trip receipts, and reconnect catch-up.

## Syntax at a Glance

```vsl
package /project/config

Queue {
    Size : Int
}

BaseService {
    RetryCount : Int = 3
    TimeoutMs  : Int = 1000
}

HttpService : BaseService {
    Port : Int = 8080
    Queues : [Queue] = [{ Size = 4 }, { Size = 8 }]
}

ApiService : HttpService {
    Port = 9090
}

FirstSize  = ApiService.Queues.#0.Size
SecondSize = /project/config.ApiService.Queues.#1.Size
```

- **Declarations & inheritance**: `Name : Type = Value`, `Name : Type { ... }`, `Name = Value`. `{}` preserves member order with unique names; `[]` uses separate `.#N` zero-based path segments.
- **Addressing & scope**: `/` locates a namespace, `.` steps into members, `.#N` indexes lists. Inside nested objects, `.Member` anchors to self, `..Member` skips self to find the nearest ancestor, and `../../Member` steps up an exact number of levels.
- **Relations & ordered bodies**:
  - `=` binds a value;
  - `<-` records a directed input relationship (e.g. `Text <- "Hi"`);
  - `->` records a forward target or callback block (e.g. `Then -> Print`, `OnLoaded -> { ... }`);
  - `<->` records a bidirectional relationship;
  - `=> { ... }` / `=> [ ... ]` declares an ordered body that a graph or workflow Profile can interpret as execution flow.
- **Metadata**: `#[...]` is the single mount entry (e.g. `#[ReadOnly, Unique]`, `#[Align(16)]`, `#[Range{ min = 1, max = 64 }, Default]`). Inline/category mounts precede their host; trailing groups may contain only `!ref` references (`X = 1 #[!Common]`). Top-level `!Name = [...]` declarations live outside the object tree, preserve shared references, and forbid nested mounts inside payloads.

## Quick Start

Requires CMake 3.21+, a C11 compiler, and a C++20 compiler. All three examples run entirely in memory with no network calls or workspace writes.

```sh
cmake -S . -B build/start -DCMAKE_BUILD_TYPE=Release -DVSL_BUILD_TESTS=ON -DVSL_BUILD_EXTENSIONS=OFF
cmake --build build/start --config Release --target sdk_deliver sdk_validate sdk_reload
ctest --test-dir build/start -C Release -R "^sdk_(deliver|validate|reload)$" -V
```

| Problem | Runnable Source | Expected Output |
|---|---|---|
| Freeze two configs into one artifact and reopen to read `RefreshMs` | [C11 · Deliver & Read](examples/sdk/deliver.c) | `documents=2 RefreshMs=250` |
| Catch a type error in an override layer before delivery | [C++ · Compose & Validate](examples/sdk/validate.cpp) | `rejected: /Queues/1/Size` |
| Reject an invalid update while safely switching to the next generation | [C++ · Local Hot Reload](examples/sdk/reload.cpp) | `generation 2: 16 -> 32` |

See [docs/use-cases.md](docs/use-cases.md) for undo, incremental checks, and typed offline delivery ([pack_types.c](examples/sdk/pack_types.c) / [read_types.cpp](examples/sdk/read_types.cpp)).

## Choosing an Interface

| Need | CMake Target | Notes |
|---|---|---|
| C11, FFI, or dynamic loading | `verySL::vsl_c_shared` | Module table lookup via `vsl_get_api` ([vsl_base.h](src/c_api/include/vsl/vsl_base.h)); legacy v1 API remains available |
| Static integration of the full C API | `verySL::vsl_c` | Same tables as shared library; enable CXX in static consumers |
| C++20 wrapper with identical status codes | Either target above | [vsl.hpp](src/c_api/include/vsl/vsl.hpp) provides typed table loading and RAII handles |
| Direct model, AST, rules, or tooling | `verySL::core` | Native C++ API ([api-guide.md](docs/api-guide.md)); not a cross-compiler ABI |
| Runtime memory binding & sync (AoS / SoA / ECS) | `verySL::vsl_bind` | Unidirectional `MemorySource` / `MemorySink` primitives + composable `SyncBridge`, SIMD chunk diff, batch extensions ([guide](docs/runtime-bind.md)) |
| Offline artifact validation, defaults & hot reload | `verySL::vsl_offline` | `Offline` component; no repository or type source files required |
| Read-only `bake` release packs | `verySL::runtime` | Standalone reader (`VSL_RUNTIME_ONLY=ON`) |

Release `-O3` (`macOS arm64`) `vsl_bind` benchmarks (`test_bind --bench`):
- AoS Shadow Watch (1,000 objects × 11 fields): `0.135 ms/tick`
- AoS Push Dirty (1 dirty object / 1,000): `0.0001 ms/tick`
- SoA SIMD Chunk (10,000 entities × 4 columns): `0.007 ms/tick` (~`0.7 ns/entity`)

## Install into Your Project

```sh
cmake --build build/start --config Release
ctest --test-dir build/start -C Release --output-on-failure
cmake --install build/start --config Release --prefix build/sdk
cmake -S examples/sdk -B build/consumer -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$PWD/build/sdk"
cmake --build build/consumer --config Release
ctest --test-dir build/consumer -C Release -V
```

```cmake
find_package(verySL CONFIG REQUIRED)
target_link_libraries(app PRIVATE verySL::vsl_c)
target_compile_features(app PRIVATE cxx_std_20)
```

Pure C11 consumers omit the last line. To consume only the offline component, use `find_package(verySL CONFIG REQUIRED COMPONENTS Offline)` and link `verySL::vsl_offline`.

## CLI & Workspace

```sh
vsl codemod --workspace ./assets --rename-field Config:hp=health --dry-run
vsl codemod --workspace ./assets --rename-field Config:hp=health --backup ./backup --journal ./change.vsuj
vsl undo --workspace ./assets --journal ./change.vsuj
vsl bake --workspace ./assets --out ./dist/assets --jobs 8
```

- `undo` verifies post-write file hashes and refuses to overwrite later edits.
- `compose` merges objects weakest-to-strongest; `sparse-over` outputs replayable overlay layers.
- `bake` builds incrementally by content hash into a dedicated output directory (`--full` forces a rebuild).

Run Python reference prototype tests with `python3 -m unittest discover -s prototype/tests`.

## Documentation Map

| Topic | Reading Order |
|---|---|
| Language & Semantics | [Positioning](docs/positioning.md) → [Grammar](grammar/verysl.ebnf) → [Language Spec](docs/spec.md) → [Metadata](docs/metadata.md) |
| Format & Packages | [Binary Format](docs/wire-format.md) · [Packages & VFS](docs/language-package-vfs.md) |
| Integration & ABI | [API Guide](docs/api-guide.md) · [Use Cases](docs/use-cases.md) · [C ABI Design](docs/c-abi.md) |
| Sync & Runtime | [Online Replication](docs/online/online.md) · [Layer Sync](docs/online/layer-sync.md) · [Runtime Bind](docs/runtime-bind.md) · [Read-Only SDK](docs/shipping-bake-architecture.md) |
| Architecture & Index | [Architecture](docs/architecture.md) · [Decisions](docs/decisions.md) · [Project Cache](docs/project-cache.md) · [All Docs](docs/README.md) |

## Relationship to JSON, YAML, and Protobuf

JSON and YAML excel at human-friendly data exchange; Protocol Buffers excel at fixed message schemas and compact wire serialization. verySL targets the full lifecycle from declaration to runtime—relationships, type checking, layered overrides, editing, diffing, delivery, and generation-safe switching—and converts cleanly at system boundaries rather than trying to replace them.

## Acknowledgements & Design References

Key syntax and engineering ideas adopted in verySL:

- **[CUE](https://github.com/cue-lang/cue)** — Unified syntax for schemas, constraints, defaults (`#[Range{ ... }, Default]`), and instance data.
- **[Nickel](https://github.com/tweag/nickel)** — Separating type declarations (`Port : Int = 8080`) from concise overrides (`Port = 9090`).
- **[HOCON](https://github.com/lightbend/config)** — Minimalist declaration style and direct path references (`ApiService.Queues.#0.Size`).
- **[OpenUSD](https://github.com/PixarAnimationStudios/OpenUSD)** — Weak-to-strong layered composition (`compose`) and replayable sparse overlays (`sparse-over`).
- **[Rust](https://github.com/rust-lang/rust)** — `#[...]` attribute mount syntax with explicit diagnostic codes (`E0133`, `E0135`) to eliminate ambiguity.
- **[TypeScript](https://github.com/microsoft/TypeScript)** — Structural typing, precise error paths, and integrated LSP tooling.
- **[LLVM](https://github.com/llvm/llvm-project)** — Layered IR lowering (R1–R4 rule pipeline) with provenance tracking.
- **[Unreal Engine Iris / `FRepLayout`](https://dev.epicgames.com/documentation/en-us/unreal-engine/iris-replication-system-in-unreal-engine)** — Runtime bitmap `ChangeMask`, dense slot scheduling, `SubObjectSpan` skipping, dormancy/priority scheduling, and `KeyedListTracker` deltas in `vsl_bind` (public documentation concepts only; no UE source code included).

## License

[Mozilla Public License Version 2.0 (MPL-2.0)](LICENSE).
