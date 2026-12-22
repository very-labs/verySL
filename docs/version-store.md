# 18 · VersionStore / Lore 对齐设计（检查结论）

> 历史评审：下文“没有”指 V0 实施前。当前已有 [C++ VersionStore](../src/vcs/include/vsl/vcs/version_store.hpp)、Local 与 Pack。对外契约以[纯 C ABI 设计](c-abi.md)为参考。

---

## 1. 先区分：现有“版本”不是 VersionStore

| 现有机制 | 实际作用 | 不是 |
|---|---|---|
| VSLB `version=0` + feature bits | 二进制线格式兼容 | 资产 revision |
| `Profile.version` | 语义包版本字段 | 版本库 revision |
| `#[Version]` / `AssetRecord.Version` | 领域 schema 版本 | 历史/分支/层 |
| UE `PackageSummary` / `CustomVersion` | UE 资产载荷版本 | VCS/Lore revision |
| `ProjectCache` snapshot/bundle | 按 content hash 缓存 | 历史、分支、依赖 as-of |
| `FileStamp` | mtime/size/hash freshness | 版本历史 |
| `WorkspaceSnapshot` | 当前 Workspace 的导出缓存 | 多 revision 语义索引 |

`ProjectCache` 的 key 是 **content hash + cache format**，没有：

- revision id / parent revision；
- branch / stream / changelist；
- author/commit message；
- layer / mount / metadata；
- 文件历史/rename lineage；
- “as of revision” 依赖图；
- 多版本并存的语义索引。

---

## 2. VersionStore 能力需求（Lore 对齐）

版本库需要两类能力：

```text
VCS / CAS 数据面
  revision resolve, read blob at revision, history, layer, metadata, CAS/dedup

语义索引面
  file → model hash / ABI hash / dependencies
  entity timeline / rename lineage
  dependency as-of / impact slice
  ABI gate
```

Lore 相关原语大致是：

- revision / file action / metadata key；
- content-addressed blob；
- layer（按 metadata 匹配）；
- 多层 bundle；
- BLAKE3 内容寻址。

版本库适配器需要把这些映射到 verySL 的 L0/VSLB/Workspace 上，而不是让 L0 感知 Lore。

---

## 3. verySL 已有可复用基础

| 能力 | 现状 | 可直接用于 VersionStore |
|---|---|---|
| 内容寻址 | XXH3-64 Merkle / VSLB | CAS key、blob 去重 |
| 文本/二进制同构 | `.vsl` ↔ `.vslb` | 存 VSLB，按需打印 |
| 结构 Diff/Patch | L0 `DELT` / `VSLD` | revision 间增量 |
| Span / SRCE | VSLB 可选 section | 历史版本定位 |
| Workspace snapshot | docs/symbols/deps 导出 | 单 revision 语义索引 |
| name index | Workspace | 跨 revision 符号查询 |
| Profile | 类型/规则/契约 | 语义上下文 |
| C ABI | FFI | 外部 VCS/Lore 适配 |

缺的是 **版本库层**，不是 L0 能力。

---

## 4. 建议的 API 边界

放在 L5 / optional extension，不进入 L0–L4：

```cpp
namespace vsl::vcs {

struct Revision {
    int64_t id = 0;          // local monotonic revision
    std::string vcs_ref;     // CL / git sha / svn rev / lore hash
    std::string parent_ref;
    std::string branch;
    std::string author;
    std::string message;
    int64_t timestamp = 0;
};

struct BlobRef {
    std::string hash;        // content-addressed (BLAKE3/XXH3)
    uint64_t size = 0;
    std::string media;       // "vslb" | "vsl" | "uasset" | ...
};

struct LayerBinding {
    std::string layer;       // engine_schema / bootstrap / project_schema / project_assets
    std::string mount;
    std::string metadata_key;
    std::string metadata_value;
    Revision revision;
};

class IVersionStore {
public:
    virtual ~IVersionStore() = default;
    virtual bool resolve(const RevisionSpec&, Revision&) const = 0;
    virtual bool read(std::string_view path, const Revision&, BlobRef&) const = 0;
    virtual bool history(std::string_view path, std::vector<FileHistory>&) const = 0;
    virtual bool dependencies_as_of(std::string_view path, const Revision&,
                                    std::vector<Dependency>&) const = 0;
    virtual bool resolve_layer(const LayerBinding&, Revision&) const = 0;
};

class VersionStoreRegistry {
public:
    using Factory = std::function<std::unique_ptr<IVersionStore>(const Config&, std::string&)>;
    void register_provider(std::string name, Factory);
    std::unique_ptr<IVersionStore> create(std::string name, const Config&, std::string&);
};

}
```

Provider 建议：

- `local`：目录 + 内容寻址 CAS；
- `git` / `p4` / `svn`：外部 VCS；
- `lore`：Lore revision/layer/CAS；
- `sqlite-index`：可选的本地 bi-temporal 语义索引（不是 source of truth）。

---

## 5. CAS 与 revision 数据模型

```text
revision
  ├─ id, parent, vcs_ref, branch, author, message, timestamp
  └─ entries
       path -> {
         blob_hash      // VSLB bytes
         text_hash
         model_hash
         export_hash
         abi_hash       // 语义 ABI，不是 model hash
         action         // Keep/Add/Delete/Move/Copy
         from_path
       }
```

- blob 存 VSLB（可选 SRCE/SPAN）；
- text 可由 VSLB 打印，不必重复存；
- model_hash 用于 L0 identity；
- export_hash 用于当前 Workspace early cutoff；
- **abi_hash** 需要单独定义（见下）；
- revision 之间可用 `DELT/VSLD` 做增量。

---

## 6. 关键缺口

### 6.1 稳定实体身份 / rename lineage

当前路径是主要身份；文件 rename/move 后：

- path 变；
- Workspace symbol path 变；
- 历史/依赖 as-of 无法自然跟随。

需要：

- `AssetUid`（文件/资产级）；
- `EntryUid`（Entry 级，可选）；
- rename 事件；
- “as of revision, follow rename” 查询。

这是 VersionStore 的核心，不是 L0 能自动解决的。

### 6.2 语义 ABI hash

当前：

- `model_hash` 包含值/结构/内容；
- `export_hash` 包含导出符号和值；
- 两者都不是“只反映 ABI/契约”的稳定签名。

VersionStore 的 ABI gate 需要：

```text
abi_hash = hash(type shape + field names/types/order + trait/domain + exported symbols)
排除：值、注释、格式化、非导出内部节点
```

需要单独的 ABI projection，不能复用 `model_hash`。

### 6.3 依赖 as-of

Workspace 有当前 `using`/引用图，但没有：

```text
at revision R: A 依赖 B 的哪个 revision / layer
```

需要把每个 revision 的 `using`/refs 投影为持久依赖边，并支持：

- `ListDependenciesAsOf(path, rev)`
- `FindDependentsAsOf(path, rev)`
- impact slice。

### 6.4 Layer / 四层 bundle

Lore 风格通常有：

```text
engine_schema
bootstrap
project_schema
project_assets
```

verySL 对应：

- Profile/类型表：`engine_schema` / `project_schema`；
- `package`/`using` 的 bootstrap：`bootstrap`；
- 资产 `.vsl/.vslb`：`project_assets`。

需要按 metadata（engine_cl、project_cl、profile_hash）解析 layer，而不是把所有东西塞进一个 revision。

### 6.5 GC / dedup

CAS 需要：

- 内容去重；
- 标记-清除/引用计数；
- artifact/pack 级保留策略；
- 与 `ProjectCache::prune` 不同：缓存可以丢，版本对象不能随便丢。

---

## 7. 推荐落地顺序

### V0：本地 VersionStore（已落地）

实现：`src/vcs/`，目标 `vsl_vcs`，测试 `vsl_m14_vcs`（54 checks）。

- `IVersionStore` 接口 + `VersionStoreRegistry`（可注册 provider，默认 `local`）；
- revision 身份：**本地自增 `rev_id` 作主键 + `vcs_ref` 存外部标识**（CL / git sha / svn rev / Lore hash），`parent_id` / `parent_ref` 串成链；
- 存储布局：`<root>/rev/<id>.rev` + `<root>/cas/<xxh3>.vslb` + `<root>/refs/<branch>`；
- CAS：VSLB blob 内容寻址（XXH3-64），相同内容同 hash、不新增 CAS 条目；
- `commit` / `resolve` / `resolve_ref` / `list_revisions`（branch 过滤，newest-first）；
- `read_blob(rev, path)` 回到指定 revision 的 L0 Model；
- `list_files` / `history`（newest-first，含 Delete 记录）；
- `FileAction` = Keep/Add/Delete/Move/Copy（V0 只产生 Add/Keep/Delete）。

V0 明确未做：

- `export_hash` 恒为 0（需要 Profile/Workspace 上下文）；
- 依赖 as-of、ABI hash / ABI gate、rename lineage 解析、Lore layer；
- 跨进程文件锁（单写者假设）。

### V1：VCS providers

- `local` / `git` / `p4` / `svn`；
- provider registry；
- rename/action/history。

### V2：语义索引

- 每个 revision 的 WorkspaceSnapshot；
- dependencies as-of；
- name index；
- ABI hash + ABI gate。

### V3：Lore adapter

- revision/layer/metadata；
- CAS/BLAKE3；
- 四层 bundle；
- 与 `ProjectCache` 的 content hash 分开。

---

## 8. 结论

| 问题 | 回答 |
|---|---|
| 是否已实现版本库接口？ | **没有** |
| 有 Lore 对接吗？ | **没有** |
| 有 revision/history/dependency-as-of 吗？ | **没有** |
| 有内容寻址/CAS 基础吗？ | 有（VSLB + Merkle + snapshot），但只是缓存 |
| UE 版本号是 VersionStore 吗？ | 不是，是域载荷 schema 版本 |
| 应该放哪里？ | L5 / optional extension，不进入 L0–L4 |

**建议：先把 VersionStore 定义为 L5 的 `IVersionStore` + provider registry；复用 VSLB/CAS/WorkspaceSnapshot，但新增 stable UID、ABI hash、dependency-as-of 和 Lore layer adapter。**
