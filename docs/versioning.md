# 17 · verySL 版本与多版本资产设计

> 问题：verySL 现在有没有“文件/资产多版本（version）”设计？
> 结论：**格式、Profile、UE 扩展各自有版本机制；核心 L0/L1 没有通用资产版本/迁移层。**
>
> 注意：本文是 **schema/asset version**；类似 VersaStore/Lore 的 revision/CAS/layer 设计见
> [version-store.md](version-store.md)，两者不要混用。

---

## 1. 当前存在的版本轴

| 轴 | 当前位置 | 语义 |
|---|---|---|
| 语言规范 | `docs/spec.md` | 文本语法/语义主版本 |
| VSLB 线格式 | `src/codec/wire/src/vslb.cpp` `kVersion = 0` | 二进制主版本；同主版本新增 section 用 feature bits |
| Profile | `Profile` 元的 `version` 字段 | 语义包版本；目前是数据，不是核心兼容策略 |
| 文档/资产字段 | `examples/profiles/schema_codec.vsl` 的 `#[Version]` / `AssetRecord.Version` | 由 Profile 约定，核心不解释 |
| UE 包 | `extensions/ue_asset/package.hpp` 的 `PackageSummary` | `LegacyFileVersion` / `UE4Ver` / `UE5Ver` / `Licensee` / `CustomVersions` |
| UE codec | `CodecVersionContext` + `when_expr` | 版本/Flag 门控的二进制字段 |
| C ABI | `VSL_C_ABI_VERSION = 1`、`SOVERSION 1` | 宿主动态/静态 ABI |
| 缓存 | `kCacheVersion = "v1"` | shard/snapshot/bundle 格式 |

已有能力：

- VSLB 拒绝未知主版本（`docs/07`：`version` 不同直接拒绝）；
- 同主版本可通过 feature bits + section length 跳过未知 section；
- Profile 可以声明 `version` 和版本化类型/字段；
- UE 扩展已经支持 UE4–UE5.8 的包版本、`CustomVersion` 注册表、`ObjectVersion` 提取和 `When` 门控；
- `extensions/detail_schema` 是展示层，不涉及资产版本。

---

## 2. 明确的缺口

### 2.1 核心 L0/L1 没有“资产版本”

- `.vsl` 文件没有文件头版本字段；
- L0 `Model` 没有 `asset_version` / `schema_version` 字段；
- VSLB 的 `version` 只是**线格式版本**，不是资产版本；
- 核心不做“同一资产 v1/v2 并排加载”。

### 2.2 没有自动迁移

`docs/07` 明确：

> 不做“跨版本自动迁移”（version 不同直接拒绝；迁移工具另做）。

因此当前策略是：

```text
格式不兼容 -> 拒绝
业务/资产不兼容 -> Host/Profile 自己处理
```

### 2.3 Profile 的 `version` 还没形成强契约

`Profile.version` 只存在于元模型字段；L2 loader 没有把它变成：

- 读端最低版本检查；
- 字段 `since` / `removed`；
- 迁移链；
- 兼容矩阵。

### 2.4 UE 扩展是“领域版本系统”，不是核心通用方案

`extensions/ue_asset` 证明了 verySL 可以承载多版本资产：

- `FPackageFileSummary` 的 UE4/UE5/Legacy 版本；
- `CustomVersionContainer`（Enums/Guids/Optimized）；
- `CodecVersionContext` + `When` 条件；
- `extract_object_versions_to_vsl` 从 `ObjectVersion.h` 生成版本表。

但这些都属于 UE Host/Profile，**没有反向污染 L0–L5 核心**。

---

## 3. 建议的通用设计边界

建议明确四条互不混用的版本轴：

```text
1. FormatVersion  — VSLB / 文件容器
2. ProfileVersion — L2 语义包
3. DocumentVersion— 文档 schema（Profile 约定）
4. AssetVersion   — 上层领域载荷（Host 约定）
```

### L0/L1

- 只保留 **FormatVersion**；
- 不增加资产版本字段；
- VSLB 未知主版本拒绝，feature bits 处理兼容新增；
- 文本 `.vsl` 不强行加文件头；资产版本是文档内容/Profile 的事。

### L2 Profile

建议增加可选的版本契约（仍由 Profile 数据表达，不加关键字）：

```vsl
VersionPolicy : Type {
    kind = .record
    fields = [
        { name = "min_reader", type = uint32 }
        { name = "current", type = uint32 }
        { name = "allow_unknown_fields", type = bool, default = false }
    ]
}
```

字段/类型可带：

```vsl
#[Since{ v = 2 }]
Health : int32 = 100

#[Removed{ v = 3 }]
OldHealth : int32
```

这些 decorator 应由 **Profile 定义**，不是核心硬编码。

### L3/L4

- L3：检查 `DocumentVersion`/`ProfileVersion` 是否在读取端支持范围；
- L4：提供声明式 **migration rule**（R4 或独立 Migrate stage），把旧文档转成当前 schema；
- 没有 migration 时明确报“不支持版本 X”，不静默降级。

### Host

- `AssetVersion` 由 Host 决定；
- UE 的 `UE4Ver/UE5Ver/CustomVersion` 继续留在 `extensions/ue_asset`；
- Host 可以把版本映射成 Profile 的 `DocumentVersion`，但核心不感知 UE 版本号。

---

## 4. 推荐的文件/文档形态

不建议在 `.vsl` 顶部增加新的 frame 指令。可选做法：

1. **Profile 约定字段**（当前 UE/schema_codec 做法）：
   ```vsl
   Schema = 3
   Asset : AssetRecord { Version = 3, ... }
   ```
2. **文档级 Entry**：
   ```vsl
   #[Version{ schema = 3, min_reader = 2 }]
   Document : DocumentMeta { ... }
   ```
3. **容器级 sidecar**：`.vslb` 外层 manifest 记录 profile hash + schema version；VSLB 本身仍只承载 L0。

推荐 1 + 3：
- 文档内容用 Profile 字段表达版本；
- 缓存/分发层用 manifest 记录上下文；
- 不把域版本塞进 L0。

---

## 5. 多版本并存策略

如果未来需要同一资产多版本：

```text
asset/
  v1.vslb
  v2.vslb
  manifest.vslm { schema, profile_hash, content_hash, ... }
```

- 每个版本是独立 L0 文档；
- 不把多个版本合并进一个大 Model；
- Profile/Host 负责版本选择、迁移和兼容提示；
- cache 的 key 必须包含 `profile_hash + schema_version`。

---

## 6. 当前结论

| 问题 | 回答 |
|---|---|
| 有 VSLB 格式版本吗？ | 有，`version=0` + feature bits |
| 有 Profile 版本字段吗？ | 有，但还不是强兼容契约 |
| 有通用文件/资产版本吗？ | **没有** |
| 有自动迁移吗？ | **没有**；格式不兼容直接拒绝 |
| 有领域多版本实现吗？ | **有**，在 `extensions/ue_asset` |
| 多版本能并存吗？ | 作为多个独立文档/shard 可以；核心不提供合并/迁移 |

**建议：先把“格式版本 / Profile 版本 / 资产版本 / ABI 版本”分开；核心只承诺格式版本，资产版本交给 Profile + Host。**
