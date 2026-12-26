# verySL Documentation Index

[English](README.md) · [简体中文](README.zh-CN.md)

Browse design specs, wire formats, and integration guides by topic.

## Getting Started & APIs
- [positioning.md](positioning.md) — Language positioning and core design principles
- [use-cases.md](use-cases.md) — Common use cases and runnable examples
- [api-guide.md](api-guide.md) — C and C++ interface map
- [c-abi.md](c-abi.md) — Stable C11 function-table ABI architecture

## Language & Binary Format Specifications
- [reference-spec.md](reference-spec.md) — Formal normative language specification (CUE-style; grammar: [../grammar/verysl.ebnf](../grammar/verysl.ebnf))
- [spec.md](spec.md) — Detailed addressing & metadata specification notes
- [metadata.md](metadata.md) — Grouped metadata, references, and independent declarations
- [wire-format.md](wire-format.md) — `.vslb` binary wire format
- [memory-layout.md](memory-layout.md) — Memory layout and view conventions

## Architecture, Packages & Versioning
- [architecture.md](architecture.md) — Layered architecture overview
- [decisions.md](decisions.md) — Key design decision records
- [language-package-vfs.md](language-package-vfs.md) — Packages, addressing, and VFS adaptation
- [project-cache.md](project-cache.md) — Project-level content-addressed cache
- [shipping-bake-architecture.md](shipping-bake-architecture.md) — `bake` and standalone read-only runtime SDK
- [versioning.md](versioning.md) — Schema and asset versioning
- [version-store.md](version-store.md) — VersionStore and provider registry design
- [lore-provider.md](lore-provider.md) — Optional Lore backend capability notes
- [lore-local.md](lore-local.md) — Optional local Lore and C transaction API

## Runtime Memory Sync
- [runtime-bind.md](runtime-bind.md) — Engine-agnostic unidirectional primitives, `vsl_bind`, and batch extensions

## Online Replication, Windows & Persistence
- [online/online.md](online/online.md) — Online replication and recovery guide
- [online/online-bench.md](online/online-bench.md) — Online replication benchmarks
- [online/layer-sync.md](online/layer-sync.md) — Sparse edits and queue synchronization
- [online/live-c.md](online/live-c.md) — Live C API and lifecycle
- [online/feedback.md](online/feedback.md) — Prediction and operation receipts
- [online/persistence.md](online/persistence.md) — Durable recovery and storage callbacks
- [online/journal-faults.md](online/journal-faults.md) — Journal fault and recovery verification
- [online/store-concurrency.md](online/store-concurrency.md) — Storage concurrency constraints
- [online/storage-c.md](online/storage-c.md) — Storage C API
- [online/window.md](online/window.md) — Paginated windows and live suffixes
- [online/window-c.md](online/window-c.md) — Window C API
- [online/window-cache.md](online/window-cache.md) — Offline page and text cache

## Blob Modules
- [online/blob.md](online/blob.md) — Blob overview
- [online/blob-blocks.md](online/blob-blocks.md) — Block model
- [online/blob-c.md](online/blob-c.md) — Blob C API
- [online/blob-cache.md](online/blob-cache.md) — Blob cache
- [online/blob-live.md](online/blob-live.md) — Blob live sync
- [online/blob-persistence.md](online/blob-persistence.md) — Blob persistence
- [online/blob-store.md](online/blob-store.md) — Blob storage
- [online/blob-window.md](online/blob-window.md) — Blob window

## Domain Extensions (Unreal Engine)
- [../ue/VerySL/README.md](../ue/VerySL/README.md) — UE plugin integration and offline blueprint/dependency queries
- [../ue/VerySL/ue_asset/README.md](../ue/VerySL/ue_asset/README.md) — `ue_asset` offline reader, codecs, and tests
- [../ue/VerySL/ue_asset/docs/bootstrap.md](../ue/VerySL/ue_asset/docs/bootstrap.md) — Bootstrap reflection and metadata export
- [../ue/VerySL/ue_asset/docs/graph-node-registry.md](../ue/VerySL/ue_asset/docs/graph-node-registry.md) — Graph node registry
- [../ue/VerySL/ue_asset/docs/ue-asset-bridge.md](../ue/VerySL/ue_asset/docs/ue-asset-bridge.md) — Layered codec extension and migration
- [../ue/VerySL/ue_asset/docs/ue-asset-representation-architecture.md](../ue/VerySL/ue_asset/docs/ue-asset-representation-architecture.md) — Unified UE asset representation (`EventGraph`, `#[UeMeta]`, `#[UeSlot]`, `#[UeResidual]`)
