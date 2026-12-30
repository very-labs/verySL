# Loose-file UE baselines

```sh
vsl-ue archive Input/Example.uasset --store Objects --out Baseline.vsl
vsl-ue restore Baseline.vsl --store Objects --out Recovered/Example.uasset
```

The unit is one nonempty `.uasset` or `.umap` and its existing same-stem `.uexp`, `.ubulk`, `.uptnl`, `.m.ubulk` and `.upayload` files. Either package extension is supported; restore cannot change the package kind. It can change the base name on disk but does not rewrite paths inside the bytes. Ambiguous neighbors, symlink files and extra recognized sidecars at the destination are errors. Restore replaces matching destination files.

`loose-files-only` means exact bytes, not a self-contained dependency graph or a guarantee of loadability. Files without a recognized trailer are opaque. A recognized malformed trailer or an unfetched referenced or virtualized trailer payload fails the operation. No resolver fetches missing bulk files, external dependencies or container data. The archive does not infer absent files from arbitrary export data.

The version 1 VSL manifest is canonical UTF-8 with LF line endings. Entries use allowlisted suffixes, byte counts and lowercase BLAKE3-256 digests. Each object lives directly under the store with its digest as its filename. `ManifestBlake3` covers the bytes preceding that field's line. Restore and in-memory reads require exact canonical serialization, including order and whitespace. These checks detect corruption, not replacement of the manifest by an untrusted writer.

`read_baseline_asset(manifest, store, bytes, error)` accepts only a single `.uasset` with no sidecars. It verifies the object as restore does, additionally validates recognized local payload headers, and replaces `bytes` only on success. It writes no files. The offline editor still checks the UE package layout and whether the intended edits are supported.

For that single-file case, both [asset plan commands](asset-plans.md) accept `--manifest` and `--store` **instead of** `--base`. No restored file is needed. Keep outputs outside the store. A JSON plan for the editor still requires a matching original in the project when executed.

```sh
vsl-ue apply-offline Edit.vsl --manifest Baseline.vsl --store Objects --out Edited.uasset
vsl-ue plan Edit.vsl --manifest Baseline.vsl --store Objects --out Check.json
```

Use exclusive access to the input, store and destination. Each operation holds the unique file contents in memory and uses the existing staged batch writer with rollback on reported publication errors. Archive publishes the manifest last; restore publishes the main file last. This is not a crash-atomic transaction or isolation from concurrent readers. For an in-use project, restore to a separate directory and review it before switching consumers.
