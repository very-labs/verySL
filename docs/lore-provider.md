# 23 · Lore 原生 Provider：场景与 C API 核对

2026-12-20，核对上游 [EpicGames/lore `518291a3448e51fbf3acc80f1e099956b29573ac`](https://github.com/EpicGames/lore/tree/518291a3448e51fbf3acc80f1e099956b29573ac)，以下行号均对应此提交的 [lore.h](https://github.com/EpicGames/lore/blob/518291a3448e51fbf3acc80f1e099956b29573ac/lore-capi/lore.h)。这是公开头声明与契约评估，不是 SDK 链接、服务器互通或压力测试报告。

**结论：可以作为首选的可选内置后端。** 不必为每次读取启动命令行，也不必为提交先修改宿主工作树。优先验证 Storage + Revision Graph + Revision Tree 三组接口。工作区命令和服务能力另行接入；统一快照、语言语义历史和发布确认仍由 verySL 负责。对外遵守 [22 · 纯 C ABI](c-abi.md)，不转发上游结构体。

## 1. 能力矩阵

后续验证：P0 实测已完成 C11 与 C++20 动态链接、内存库读写、历史和双写竞争；其余能力仍按本页的声明级评估处理。

“直接”指公开 C 头有对应原语，仍须经集成验证；“组合”需适配器串联多个操作或加入策略；“自建”指不能把后端近似功能当作语言契约。

| 场景 | 结论 | 公开接口与限制 |
|---|---|---|
| 本地库、内存库、绑定远端 | 直接 | `lore_storage_open` / `lore_storage_close`（6428–6456）。已有目录和全新内存库互斥，远端配置需显式启用。新建持久仓库另走 `lore_repository_create`。 |
| 分支、HEAD、序号或签名 | 直接 | `lore_revision_graph_branch_resolve`、`lore_revision_graph_revision_resolve`（7671–7694、17548–17567）。按分支解析时 `revision_number=0` 表示最新版本；不要与加载空树的零哈希混用。外部系统 ref 不由 Lore 通用解析。 |
| 指定版本列目录、读单文件 | 组合 | `lore_revision_tree_load`、`lore_revision_tree_list_children`、`lore_revision_tree_resolve_path`、`lore_revision_tree_node_info`、`lore_storage_get`。不改变工作副本，但可能填充本地缓存。`lore_file_dump` 参数只有地址或路径，不是通用的 path@revision 入口。 |
| 大文件、范围读、预取 | 直接 | `lore_storage_get` 的 `offset/length/streaming/data_out`（6522–6552）；`lore_repository_prefetch` 可预取版本内容。不能假设连续内存映射或跨回调借用。 |
| 多文件提交与并发写 | 组合 | `lore_storage_put` 预写内容，内存树增改删移，`lore_revision_tree_commit` 冻结并竞争单分支 tip。区分树句柄恢复、分支可见性和远端发布，见下文。 |
| 移动、复制与谱系 | 部分 | `lore_revision_tree_move` 支持移动；当前树接口未见对等的 copy。`lore_file_dirty_copy` 属于暂存工作区，`lore_storage_copy` 属于存储分区。用已有内容创建新节点不自动证明复制谱系。 |
| 分支历史、文件变化、版本比较 | 直接 + 组合 | `lore_revision_history`、`lore_file_history`、`lore_revision_diff`、`lore_branch_diff`。核对这些工作区入口与无工作区 store 的适用范围；文件历史有起点、分支、长度和深度（5561–5572）。稳定分页、游标、跨移动查找另验。 |
| 分支合并 | 部分 | 树提交可给 `parent_other`，可记录双亲，但调用者要先形成完整合并结果。`lore_branch_merge_start` 等工作区流程不是 verySL 的语义合并器。 |
| 版本元数据和跨库层匹配 | 组合 | `lore_layer_add`、`lore_layer_list`、`lore_revision_graph_revision_find_value`（6083–6107、18263–18281、18328–18343）。支持按元数据键对齐；固定多仓库结果、混合 Provider 和重放清单由上层实现。 |
| 文件历史依赖和反向依赖 | 直接 | `lore_file_dependency_add`、`lore_file_dependency_remove`、`lore_file_dependency_list`（5775–5819）。可按版本、标签、方向、递归和深度查询。未证明工作区依赖写入可与树事务同批发布。 |
| 稀疏同步、工作区状态、锁 | 直接，有条件 | `lore_revision_sync` 支持根文件、依赖标签、深度和视图；链接内的根文件会被跳过（6299–6318）。`lore_repository_status`、`lore_lock_file_acquire`、`lore_lock_file_release` 是可选扩展。同步可能改写本地，不能替代 fetch。 |
| UID 历史、实体级影响、导出兼容性 | 自建 | 从固定 Document/Package 提取 UID、声明、引用、导出摘要和反向边；按 Snapshot 重建。文件移动、文件依赖、内容相同都不证明实体相同。 |
| 多仓库原子提交、持续可用的历史快照 | 不承诺 | 未见跨仓库事务契约。先固定各版本，再发布单份引用清单；长期重放需保留内容或离线打包。部分失败不能宣称全部发布。 |

## 2. 首条可验证的读路径

1. 每个仓库绑定 store 和非零 repository partition。根据调用方策略限定本地或远端。默认解析可能先远端后本地，二者同一编号可对应不同签名；逐位置处理结果，不能用最后一个回调覆盖前一个。没有记录且终态成功也不代表命中。
2. 将分支名称解析为 ID，再将选择器解析为确定签名。加载该签名的树，按仓库相对路径解析节点，区分目录、文件和链接，读取实际仓库、节点大小和地址（3194–3219）。地址保留 hash 与 context，不用模型哈希替代。首版对不能安全解析的链接拒绝跟随。
3. 先检查大小上限，再按已知大小分配 Buffer，把 `data_out` 指向其可写空间。读成功后核对实际长度，冻结 Buffer 并在其上打开验证过的 VSLB View。这样避免回调到宿主的二次复制，不承诺存储到内存全程零拷贝。`length=0` 表示读至结尾，零字节文件单独测试。失败时丢弃输出。
4. 分块模式下按调用与条目 ID 收集事件；既检查逐项结果也检查最终结果，不能把截断当成功。事件数据只在回调内有效（5189–5191）；若需保留则复制。Document 持有自身 Buffer，不依赖已关闭的树。结束时 `lore_revision_tree_close`，最后关闭 store。

## 3. 独立树事务，而不是修改用户工作区

```text
begin(expected_base) → load 独立树 → put 内容 → 按项暂存树编辑
   → 设置本次元数据 → commit → 核实本地结果 → 可选发布与远端核对
```

- 初始树的 `revision_hash` 为零；正常写入必须加载调用方固定的基线，不能在提交时重新加载 HEAD。`lore_revision_tree_add`、`lore_revision_tree_modify`、`lore_revision_tree_delete`、`lore_revision_tree_move` 处理编辑；内容由地址与大小关联。任一项失败使该批不可提交，关闭私有树，未引用内容按后端策略回收。
- 分支不是 commit 参数。空树首提交需用 `lore_revision_tree_metadata_set` 写 `branch`；后续默认沿用已加载分支。`message` 与用于对齐的自定义元数据需每次显式设置，不能假设继承（17449–17460）。
- 提交对句柄全有或全无；普通失败可保留暂存态，恢复本身失败则句柄不可复用。同句柄提交串行，回调重入有死锁风险。不同句柄通过分支 tip 比较更新竞争。冲突和空提交均可能返回 `INTERNAL`，要读取终态 `new_tip_hash` 等结构化结果，不能只按错误码或英文消息分类（17462–17489、17510–17525）。
- `remote_write=1` 是请求。离线、local-only、调用指定 local 或未配置远端时，可能成功但没有上传（17502–17508）。要求远端发布时先检查配置，再核对远端确切签名与目标分支可达性；必要时使用 `lore_revision_graph_branch_push`。不可只凭本地成功或远端存在同一内容块判定已发布。若远端 tip 已前进，需核实祖先关系或返回未确认。
- `lore_revision_tree_commit_async` 开始写入后不再接受取消（17530–17546）。取消请求不等于已回滚。收到终态前持有输入、回调上下文和句柄。提交结果未知时先对账，不重新执行全部编辑。

## 4. 层匹配与历史正确性

`lore_revision_graph_revision_find_value` 从指定起点沿第一父链取最近的类型和值都相等的记录。数字 `25` 不等于字符串 `"25"`；在适配器中验证元数据标签和 UTF-8 后再调用。深度 0 表示完整第一父链，不是遍历所有合并父版本。离线历史缺页可能提前结束且无命中；不能据此断言全库没有匹配。

因此 Snapshot 必须记录起点、类型化条件、匹配策略和已解析的不可变签名。若要求唯一命中或全图查询，不能仅用“最近一个”作证。原生层配置不等于包内成员覆盖。外部后端无元数据查询时允许显式指定版本组合，不允许悄悄换成 HEAD。

## 5. P0 / P4 验证清单

| 验证 | 通过条件 |
|---|---|
| SDK 与构建 | 固定同提交头和库，C11、C++20 消费者实际链接；三平台分别验证静态或动态部署、初始化和关闭；关闭 Lore 后核心仍能单独安装。 |
| 本地最小回环 | 新建分支和首提交，写普通文本、含零字节的 VSLB、空文件和分片大文件；第二版增改删移。关闭重开后按两个签名读取，逐字节、逐路径核验，工作区无变化。 |
| 失败注入 | 两个句柄同基线并发提交，只允许一方推进 tip；核对失败方实际 tip。另测空提交、批中失败、取消、进程重启和未确认提交，不泄漏部分可见文件。 |
| 远端与离线 | 本地与远端同号异签、无远端却请求上传、发布断线、远端先行推进、离线缺块，均不误报成功或回落到旧值。 |
| 层和语义 | 不同类型同字面值、重复匹配、仅第二父链匹配、缺页、命中后 HEAD 变化、跨库混合 Pack；快照重放不漂移，UID 和影响分析与全量重建一致。 |
| 对照后端 | 对纯 C 模拟后端、Pack、Local、Lore 跑同一套只读契约，按声明能力分别测试写入；未验证特性不得置位。 |

上游项目为 [MIT](https://github.com/EpicGames/lore/blob/518291a3448e51fbf3acc80f1e099956b29573ac/LICENSE)。分发时保留版权与许可文本，按实际链接依赖核查第三方 notices。此评审不引入运行时依赖、不复制上游源码，不把开发分支头文件视作长期稳定的二进制契约。
