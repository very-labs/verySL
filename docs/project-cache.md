# 15 · verySL 项目缓存：类 PCH 的语义 preamble + shard bundle

> 问题：verySL 是否可以做类似 C++ PCH 的缓存，把多个文件/片段按规则合并进一个 cache，加速后续加载？
> 结论：可以，但不应该把整个项目合并成一个“大 Model”；应分三层缓存，按内容/上下文 key 合并 shard。

---

## 1. 先明确 PCH 的类比边界

C++ PCH 解决的是：

- 头文件被反复预处理/解析；
- 模板实例化、inline body 等昂贵语义工作；
- 同一个 compile context 下复用 AST。

verySL 没有预处理器、头文件包含和模板，但有类似物：

| C++ | verySL 对应 |
|---|---|
| preamble / headers | `package`、`using`、Profile/类型/规则定义 |
| compile flags / context | Profile 版本、validator/rule generation、package closure |
| PCH | **语义 preamble cache**：Profile + 导入包的导出签名 |
| object/translation unit | 单文件 L0 Model + root shards |
| linker/index | project manifest + package/symbol index |
| PCH 失效 | preamble key 变化 / 文件 content hash 变化 |

所以“类 PCH”在 verySL 里不是缓存一整篇文本，而是缓存：

```text
语义 preamble（Profile + 导入导出）
  + per-file shard（VSLB）
  + manifest / project index
```

---

## 2. 三层缓存

### L1：语义 preamble

内容：

- Profile bootstrap / 用户 Profile 的类型、字段、Domain、Trait、Overlay、Rule；
- 被 `using` 导入的 package 的 **导出签名**（不是完整 AST）；
- 解析后的类型表、字段表、Domain 表；
- 依赖包 closure 的 export hash。

Key：

```text
cache_key = {
  format_version,
  profile_hash,
  validator_generation,
  rule_generation,
  imported_package_export_hashes
}
```

特点：

- 与具体文件内容无关；
- 同一 Profile/依赖 closure 下可被大量文件共享；
- 类似 PCH：加载后跳过 Profile/导入包的重建；
- 不包含文件 body，不包含跨文件引用图。

### L2：per-file shard

内容：

- 单文件的 L0 Model 或 root shards；
- 导出符号、export rows、export hash；
- root hashes；
- 可选 SPAN/SRCE；
- 文件 content hash / mtime / size。

Key：

```text
shard_key = {
  preamble_key,
  file_content_hash
}
```

这是增量加载的核心：

- 文件内容未变 → 直接 mmap shard；
- 内容变了 → 只重建该文件 shard；
- package/using 变化 → 失效依赖 closure。

### L3：project manifest / bundle

内容：

- 文件列表、路径、content hash、shard offset/length；
- package → files 索引；
- 符号名 → shard/offset 索引；
- 可选把多个 shard 合并成一个 `project.vslc` bundle。

Key：

```text
project_key = {
  preamble_key,
  manifest_hash,
  shard_count
}
```

---

## 3. 合并规则

“按一定规则合并到一个 cache”建议遵守：

1. **同 preamble key 才能合并**
   - 不同 Profile / 不同 rule generation / 不同导入 closure 的文件不能放进同一 bundle；
   - 否则加载时必须重新校验每个 shard，失去意义。

2. **只合并 shard，不合并语义图**
   - 不把多个文件的 Model 合成一个 L0 Model；
   - 跨文件引用在加载后由 L3 重新 resolve；
   - 避免“合并后的图”与单文件增量更新冲突。

3. **内容寻址去重**
   - shard 按 canonical bytes 的 XXH3 去重；
   - 相同文件内容/上下文只存一份；
   - manifest 记录引用。

4. **结构变化 full rebuild**
   - 插入/删除 root、重命名、package/using 变化：该文件 shard 全量重建；
   - 普通值编辑：只更新 changed root shard。

5. **原子写入**
   - 写临时文件，`fsync` 后 rename；
   - manifest 最后写，避免半成品 cache 被加载。

6. **版本/上下文隔离**
   - cache 目录按 `format_version / profile_hash / compiler_version` 分桶；
   - 不兼容直接丢弃，不做迁移。

---

## 4. 建议的 cache 布局

先目录 + manifest，后单文件 bundle：

```text
.vslcache/
  <preamble_key>/
    manifest.vslm
    preamble.vslb
    shards/
      <file_content_hash>.vslb
    project.vslc        # 可选：合并后的 bundle
```

`manifest.vslm` 逻辑结构：

```text
magic "VSLM"
format_version
preamble_key
shard_count

entry[] {
  path
  content_hash
  model_hash
  export_hash
  shard_offset
  shard_length
  flags
}
```

可选 bundle `project.vslc`：

```text
magic "VSLC"
header { format_version, preamble_key, manifest_hash, shard_count }
manifest[]
shard bytes (VSLB)
package index
symbol-name index
```

加载：

```text
stat + content hash
  → 查 manifest
  → hit: mmap shard / bundle，直接构造 Workspace entry
  → miss: parse → 写 shard → 更新 manifest
```

---

## 5. 索引分层

- manifest 存文件级索引；
- shard 存 root/Entry 位置；
- 不把完整 AST 放进全局索引。

---

## 6. 收益

大型项目启动/刷新：

- 未变文件：`stat` + manifest 命中，**0 parse**；
- 内容变了但 shard 已存在：直接 mmap；
- 只有 changed files 进入 parse；
- 跨文件查询通过 project index，不需要加载所有 Model。

对 LSP：

- `hover` / `definition` 可用 shard 索引回答；
- 打开文件才加载 live Model；
- 保存后写回 shard。

---

## 7. 风险

1. **缓存失效**：Profile/rule/validator/依赖 closure 任一变化必须让 preamble 失效；
2. **版本漂移**：format/编译器/语义版本必须进 key；
3. **原子性**：并发写 manifest、崩溃恢复；
4. **正确性**：shard 只缓存导出/结构，跨文件解析仍在加载后做；不要缓存“已 resolve 的跨文件图”；
5. **体积/eviction**：bundle 越大，首次 mmap/索引越贵；需要 LRU/大小上限；
6. **多 Profile**：不同 Profile 不能混在同一 cache；
7. **incomplete code**：dirty buffer 不写 cache，只有保存/稳定版本才写。

---

## 8. 建议落地顺序

### Phase 1：per-file shard cache（已落地）

实现：

- `ProjectCache`（`src/tools/lsp/.../cache.hpp/.cpp`）：
  - `set_dir` / `load` / `store`；
  - 文件：`<cacheDir>/v1-<content_hash>.vslb`；
  - manifest：`<cacheDir>/manifest.vslm`（content hash → shard 文件名）；
  - mmap + `wire::decode`，不经过 text parser。
- `DocumentSession`：
  - `set_cache_dir` / `project_cache()`；
  - `open_file` 命中 cache 时走 `open_model_document`，不 parse；
  - `reload_file_if_changed` 命中 cache 时替换 Model；
  - `open_document_cached` 供 `didOpen` 使用（content-addressed，dirty buffer 不写 cache）。
- LSP `initialize` 支持 `initializationOptions.cacheDir`。
- 测试：
  - 第一次 open_file 写 shard；
  - 新 session 同 cacheDir 命中，`structural_equals` + `hash_model` 与 fresh parse 一致；
  - 命中时 `files_parsed == 0`；
  - 文件内容变化 → miss → parse + 新 shard；
  - editor `open_document_cached` 命中且 `parse_calls == 0`。

当前限制：

- per-file shard + Phase 2a Profile preamble + project scan + project export snapshot 已做；
- bundle 已做；
- per-file shard eviction（mtime/LRU 近似）已做；
- 没有后台 GC、project bundle/snapshot 淘汰、package/symbol name 索引；
- manifest 是文本、单线程写；
- cache key 只有 content hash + format version（Phase 1 的 L0 Model 与 Profile 无关，所以这是正确的）；
- project-wide 扫描已做（`scan_project`），但仍没有导入包 export preamble/bundle。

### Phase 2：语义 preamble cache

目标：

- Profile + 导入包导出签名；
- key 包含 profile/validator/rule generation；
- 多文件共享。

#### Phase 2a：Profile preamble 已落地

当前先缓存 **Profile 解析后的 L0 Model**：

- `ProjectCache::load_preamble` / `store_preamble`；
- 文件：`<cacheDir>/preamble/v1-<profile_content_hash>.vslb`；
- manifest：`preamble.manifest.vslm`；
- `DocumentSession::load_profile_text`：
  - 先按 profile 文本 content hash 查 preamble；
  - 命中则 `wire::decode` + `ProfileIndex::load_model`，**不 parse profile 文本**；
  - 未命中则 parse，成功后写 preamble；
- key 只有 `format_version + profile_content_hash`；Profile Model 与当前 ProfileIndex 的组合关系由加载时 `load_model` 重新建立。

测试：

- 第一次 `load_profile_text` 写 preamble；
- 新 session 同 cacheDir 命中，`find_type("MyRec")` 正常；
- `preamble_hits > 0`。

Phase 2b（已落地，以 project export snapshot 形式）：

- `Workspace::snapshot()` / `restore()`：
  - 保存 closed docs 的 package/using/model_hash/export_hash；
  - 保存全部 ExportedSymbol（path/type/value）；
  - restore 时用一个 synthetic root shard 承载符号，保证后续 update/remove 能替换；
- `ProjectCache::load_project_snapshot` / `store_project_snapshot`；
- 文件：`<cacheDir>/project/v1-<project_key>.vslp`；
- `project_key = XXH3(sorted(path + content_hash) + format_version)`；
- `scan_project`：
  - 先 stat/hash 全部文件算 project_key；
  - 命中 snapshot → `Workspace::restore`，不 decode shard、不 parse；
  - miss → 逐文件 cache/parse → Workspace → 写 snapshot；
- LSP initialize 的 `projectRoot` 扫描复用该快照。

测试：

- 第二次扫描 `snapshot_hit=true`，`parsed=0`；
- `snapshot_hits > 0`；
- snapshot 恢复后 `workspace().find("/app/base/Port")` 可用；
- 之后 `open_file` shard 命中，跨包 `${Port}` 求值正常。

当前 snapshot 是**项目级粗粒度**：任一文件 content hash 变化都会换 project_key，下一次扫描重建。
它不是 per-package 的细粒度 export preamble；多 Profile 分桶也还没做。

#### 项目级扫描（已落地，Phase 2a 与 bundle 之间的实用层）

`DocumentSession::scan_project(root)`：

- 递归扫描 `.vsl`，忽略隐藏文件和 `.vslcache`；
- 每个文件：
  - stat + content hash；
  - 命中 per-file shard → `wire::decode`；
  - miss → parse → 写 shard；
  - 只更新 Workspace 导出符号，不跑 L3/L4，不把 Model 常驻；
  - 记录 FileStamp；
- 已打开文档（docs_）跳过，live buffer 优先；
- LSP `initialize` 支持 `initializationOptions.projectRoot`，initialize 时扫描。

测试：

- 两个 package 的临时项目，第一次 `parsed=2`；
- 第二次同 cacheDir，`cache_hits=2, parsed=0`；
- 扫描后 `workspace().find("/app/base/Port")` 可用；
- `find_document()` 为空，确认没有常驻 Model；
- 扫描后 `open_file` 命中 shard，跨包 `${Port}` 求值为 1。

### Phase 3：project bundle（已落地）

实现：

- 文件：`<cacheDir>/project/v1-<project_key>.vslc`；
- 格式：

```text
"VSLC"
u32 version
u32 shard_count
entries[] { str content_hash, u64 absolute_offset, u64 length }
payload: concatenated VSLB shards
```

- `ProjectCache::store_bundle` / `load_bundle`：
  - store 从 per-file shard 读取并拼接；
  - load 解析 offset table，逐 shard `wire::decode`；
  - 不做额外 mmap wrapper，当前整文件读入。
- `scan_project`：
  - snapshot miss 后先尝试 bundle；
  - bundle 命中 → 直接得到 content_hash → Model，跳过 per-file open；
  - scan 结束写 bundle + snapshot；
  - `ProjectScanStats.bundle_hit` / `ProjectCache.bundle_hits`。
- 仍保留 per-file shard 作为增量写回单位；bundle 是**读取优化**，不是唯一真相。

测试：

- 删除 project snapshot 后再次扫描：
  - `bundle_hit=true`；
  - `parsed=0`；
  - `bundle_hits>0`；
  - Workspace exports 仍然正确。

### Phase 4：索引与 eviction（部分落地）

已实现：

- `ProjectCache::prune(max_bytes)`：
  - 收集 `v1-*.vslb` per-file shards；
  - 按 `last_write_time` 最旧优先删除，直到总大小 <= max_bytes；
  - 同步从 manifest 删除条目并重写；
  - 返回删除数量。
- 测试：`prune(1)` 后 shard 被删；新 session `open_file` miss，`files_parsed > 0`。

未实现：

- package/symbol name 索引；
- 后台 GC / 定时 prune；
- project snapshot/bundle 的容量淘汰；
- LRU（当前是按 mtime 的 LRU 近似）。

---

## 9. 结论

**可以做，而且值得做，但不是“一个大 PCH”。**

正确形态是：

```text
语义 preamble cache（类 PCH）
  + per-file VSLB shard（增量单位）
  + project manifest/index（加载目录）
  + 可选 bundle（减少 IO）
```

关键原则：

- 按 `preamble_key + content_hash` 合并；
- 只合并 shard/索引，不合并跨文件语义图；
- 内容寻址、原子写、版本隔离；
- dirty buffer 不写 cache。

这样既能获得 PCH 式的“跳过重复语义工作”，又保留 verySL 单文件增量的能力。
