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
- [online.md](online.md) — Online replication and recovery guide
- [online-bench.md](online-bench.md) — Online replication benchmarks
- [layer-sync.md](layer-sync.md) — Sparse edits and queue synchronization
- [live-c.md](live-c.md) — Live C API and lifecycle
- [feedback.md](feedback.md) — Prediction and operation receipts
- [persistence.md](persistence.md) — Durable recovery and storage callbacks
- [journal-faults.md](journal-faults.md) — Journal fault and recovery verification
- [store-concurrency.md](store-concurrency.md) — Storage concurrency constraints
- [storage-c.md](storage-c.md) — Storage C API
- [window.md](window.md) — Paginated windows and live suffixes
- [window-c.md](window-c.md) — Window C API
- [window-cache.md](window-cache.md) — Offline page and text cache

## Blob Modules
- [blob.md](blob.md) — Blob overview
- [blob-blocks.md](blob-blocks.md) — Block model
- [blob-c.md](blob-c.md) — Blob C API
- [blob-cache.md](blob-cache.md) — Blob cache
- [blob-live.md](blob-live.md) — Blob live sync
- [blob-persistence.md](blob-persistence.md) — Blob persistence
- [blob-store.md](blob-store.md) — Blob storage
- [blob-window.md](blob-window.md) — Blob window

## Domain Extensions (Unreal Engine)
- [../ue/VerySL/README.md](../ue/VerySL/README.md) — UE plugin integration and offline blueprint/dependency queries
- [../ue/VerySL/ue_asset/README.md](../ue/VerySL/ue_asset/README.md) — `ue_asset` offline reader, codecs, and tests
- [../ue/VerySL/ue_asset/docs/bootstrap.md](../ue/VerySL/ue_asset/docs/bootstrap.md) — Bootstrap reflection and metadata export
- [../ue/VerySL/ue_asset/docs/graph-node-registry.md](../ue/VerySL/ue_asset/docs/graph-node-registry.md) — Graph node registry
- [../ue/VerySL/ue_asset/docs/ue-asset-bridge.md](../ue/VerySL/ue_asset/docs/ue-asset-bridge.md) — Layered codec extension and migration
- [../ue/VerySL/ue_asset/docs/ue-asset-representation-architecture.md](../ue/VerySL/ue_asset/docs/ue-asset-representation-architecture.md) — Unified UE asset representation (`EventGraph`, `#[UeMeta]`, `#[UeSlot]`, `#[UeResidual]`)
