# 22 · verySL 纯 C 接口架构与实施计划

状态：2026-12-20，已实现 P0 Base 2.0、P1 Document 只读模块、P2 编辑及编解码、P3 仓库读取与 Provider 注册、本地事务与默认分支远端发布接口，以及 P5 固定快照、包索引与工作层。P6 已提供引用绑定与包级元信息、Schema 与结构化原型、显式组合层、语义历史与影响分析、Artifact 离线交付和宿主绑定与本地热更新。

## 1. 对外边界与现状

宿主只依赖标准 C 头和导出符号。内部继续用 C++；不要求宿主链接 C++ 标准库接口、理解 Arena 布局、安装版本管理客户端或接触后端类型。只读运行时不因增加版本管理而依赖编译器或网络。

| 现有入口 | 保留与演进 |
|---|---|
| [C ABI v1](../src/c_api/include/vsl/vsl_c.h) | 保留 Model、View、Patch、LiveSession、Host 的符号、布局和释放函数。新 Document 复用内部实现，不把两种旧句柄强转为同一类型。 |
| [Runtime](../src/runtime/include/vsl/runtime/runtime.h)、[Blob](../src/blob_c/include/vsl/vsl_blob_c.h)、[Storage](../src/storage_c/include/vsl/vsl_storage_c.h)、[Window](../src/window_c/include/vsl/vsl_window_c.h)、[Live](../src/live_c/include/vsl/vsl_live_c.h)、[Prediction](../src/prediction_c/include/vsl/vsl_prediction_c.h) | 现有入口独立演进；复用缓冲、调度和运行时设施，不把缓存键、窗口或实时帧号当作历史版本。 |
| [IVersionStore](../src/vcs/include/vsl/vcs/version_store.hpp) | 目前以 Model、整数 revision、单父记录、同步 C++ 工厂为主。先做 Local/Pack 适配，不将其直接翻译成 C 虚表。 |
| [MountedVfs](../src/vcs/include/vsl/vcs/vfs.hpp)、[TemporalIndex](../src/vcs/include/vsl/vcs/temporal.hpp)、[Artifact](../src/vcs/include/vsl/vcs/artifact.hpp) | 复用覆盖、时间索引和发布能力；浮动挂载、按整数取前序记录都不足以表示多仓库固定快照。 |

## 2. 依赖关系与交付单元

```text
宿主 / FFI / 可选 C++ RAII
  ├─ Core：Context、Buffer、Error、Document、Query、Codec
  ├─ Authoring：Builder、Metadata、Diff、Compose、Schema、Analysis
  ├─ Version：Repository、Revision、Transaction、History → Provider
  │                                                   ├─ Local / Pack
  │                                                   └─ 宿主注册的 C 函数表
  ├─ Snapshot → 固定的 Revision / 内容 → VFS → Package / Workspace
  └─ Temporal、Artifact、Runtime、Live、Host（按需组合）
```

新头放在 `include/vsl/` 安装命名空间，按 `base`、`document`、`query`、`builder`、`codec`、`diff`、`version`、`provider`、`snapshot`、`vfs`、`temporal` 等拆分。聚合头只作便利入口。Provider 是可链接的实现或运行时注册的函数表，不要求动态库扫描。Context 维护注册表，不默认跨宿主共享全局配置。

构建拟分 `VSL_ENABLE_VERSION_CONTROL`、`VSL_ENABLE_TEMPORAL_INDEX`。已有调用方的默认 Local 行为不变；新部署显式选择 `local`、`pack` 或注册名。请求的后端不可用即报错，不自动把数据写到别的数据库。

## 3. ABI 约定

- C11 基线，C++ 包含时用 `extern "C"`。明确导出宏、调用约定和自然对齐；记录字段用定宽整数，内存长度用 `size_t`。不用跨边界的 C++ 类型、位域、可变参数、依赖编译器宽度的枚举或异常。不同位宽的内存结构不能当作磁盘或网络格式。
- 旧 `vsl_c_abi_version()` 保留 v1 语义。新入口使用独立符号前缀；拟提供 `vsl_get_api(major, module, table_size, out_table)`，按模块查询。调用者清零，库只写双方都认识的前缀，表前缀含版本和有效字节数。主版本不兼容拒绝，次版本只追加；可选操作同时检查表长、函数指针与实例能力。结构参数带 `struct_size`，保留位为零。语言、VSLB、补丁、Provider ABI、后端 SDK 各自版本化。
- 函数返回定宽状态码，值走输出参数。失败时不留下半初始化句柄；冲突、部分发布、批量逐项结果有专用结果字段。区分空值、未找到、类型错误、越界、无权限、离线缺数据、不支持、冲突、取消、结果未知。诊断对象含阶段、路径、源码位置和原始后端码，由调用者释放。禁止异常越过 C 边界。
- 字符串为 UTF-8 指针加长度，不要求结尾零；Blob 是任意字节。零长度可空，非零长度不得为空，检查长度乘法和资源上限。借用切片随其所有者失效；跨调用保留时复制或持有显式租约。库分配由库释放，Provider 内存由其 release 回调释放。自定义分配器在 Context 建立时固定。
- 不可变 Document、Revision、Snapshot 可并发读取；Builder、事务、游标单写。子句柄强持有所需资源，最后一个使用者释放后才关闭。注销 Provider 后拒绝新建，存量对象、租约、任务和回调全部退出后才可卸载。同步接口优先；异步扩展规定一次终态、取消可失败，禁止锁内重入或在完成前释放输入。

## 4. 文档、查询与编辑

Document 是不可变读取契约，首批两种后端为物化 Arena 和已验证 VSLB View。映射文件只是字节所有者。外部输入默认验证；原始内存借用需宿主保证不修改且长于所有视图，或交给带释放回调的 Buffer。显式 `materialize` 才能复制到 Arena。能力不足返回 `UNSUPPORTED`，不在查询中隐式全量解码。

| 操作组 | 契约 |
|---|---|
| 构造与编码 | parse、decode、open_view、print、encode；可选索引、结构哈希、跨度、源码分别协商。缺 HASH 不用数值 0 伪装成有效值。 |
| 访问 | EntryId 等为文档内 `uint32_t`，0 为空。按 ID 直接访问；不为节点发句柄，不为连续 ID 建哈希表。简单名称和值直接借用；复杂引用格式化提供长度查询和调用方缓冲。 |
| 寻址 | 遵循 [21 · 语言规则](language-package-vfs.md)：对象按唯一名称、列表按全部元素的零基位置；按顺序枚举不赋予对象位置寻址。声明、挂载及展开结果分别访问。 |
| 批量 | `read_many` 接受 ID 数组，等长输出按输入顺序，每项独立状态；重复 ID 合法，缓冲不足在写入前报告需要的容量。View 无索引时明确区分不支持快速寻址与路径不存在。 |
| 编辑与差异 | Builder 从空文档或显式物化的基线构建；校验通过才冻结新文档，旧 ID 不跨文档使用。Diff、Apply、Invert、DLT3 复用当前格式与基线检查。Revision Diff 先列路径变化，只对选定文档做结构差异。 |

最短读取流程（逻辑调用顺序，不是可链接示例）：`open_view → find → read_many → release`。替换为 `parse` 后复用后三步。技术验收同时核对类型、空值、复合名称、列表位置、元信息与错误语义，不要求两个后端分配相同 ID。

## 5. 版本管理：分离三种职责

| 接口 | 必须或可选 | 不负责 |
|---|---|---|
| Repository Provider | 核心只要求打开、关闭、解析固定版本、按版本读 Blob。可选枚举、变更、历史、分支、写入及发布。 | 解析语言、合并对象、推断 UID |
| Workspace 扩展 | 状态、预取、同步、锁、远端发布、稀疏同步按能力开放。 | 读历史时隐式切换工作区 |
| Semantic History | verySL 从固定版本的文档建立可重建索引，提供 UID 轨迹、依赖、反向影响和导出兼容性。 | 把后端文件重命名等同于实体身份 |

**Provider 注册。** 描述符包含 `abi_major / struct_size / name / user_data / retain / release / open / close / capabilities / resolve / read_blob`；其余用版本化子表，例如 `history`、`transaction`、`workspace`、`metadata`。注册时复制描述符、校验必需项和重复名字；打开后按实际仓库协商能力。后端私有配置通过带类型和版本的选项传递，认证交给宿主或 Provider，不写进快照和日志。枚举使用绑定固定版本的分页游标，不能用分页中的新 HEAD 续查。

**身份。** `RevisionSpec` 可选 HEAD、分支序号、签名或原生 ref。解析得到 `(provider, repository_identity, immutable_revision_key)`，外部键是不透明字节，不截断成整数；返回父版本列表，分支名、显示序号和提交信息只是附属信息。合并历史需明确第一父链或全图。EntryId 仅文档内有效，Address 仅在给定视图解释；跨版本实体靠显式 UID。模型哈希、导出摘要、存储地址、版本键和发布 ID 不互换。

**写入。** `begin(repo, branch, expected_base) → put/remove/move/copy → commit | abort`。每个事务绑定一个仓库和分支；不承诺跨仓库原子提交。写入能力拆分为批量、原子可见、条件更新、原生移动、复制谱系、远端确认。缺必需能力在首笔写前拒绝；不得把逐文件提交冒充原子事务。Blob 预写可有未引用残留；对读者只发布完整树。基线冲突返回实际 tip；调用者选择重建或放弃，不自动覆盖。

**提交结果。** 明确区分 `not_committed`、`committed_local`、`published` 和 `unknown`，同时返回新版本、实际 tip、发布诊断。已本地提交但发布失败只重试发布；超时未知先按请求标识和实际版本核对，不能自动再提交。`abort` 只丢弃未发布编辑，不回滚已可见历史。

## 6. 固定快照、挂载与语义历史

1. 将各仓库的选择器解析一次，记录实际来源、不可变版本键、源目录、挂载前缀、优先级及匹配依据；内存覆盖层必须冻结为不可变内容。可以按类型化元数据选配关联版本。必需层缺失、歧义或历史不完整时报告诊断，不用最新版本补齐。
2. 生成有序 Snapshot 清单并固定全部引用。快照是已解析的版本组合，不保证跨仓库同一时刻采样；需一致发布时以显式清单为准。重开只读固定键，不重跑 HEAD 或元数据查找。发布 Artifact 时保留内容或提供保留租约；历史已被回收时显式失败。
3. VFS 只决定逻辑路径可见性：高优先级覆盖、删除标记遮蔽下层，同优先级冲突拒绝。只有明确不存在才可向下查找；权限、损坏和离线缺块不能回落。Package 再按语言规则构建 Root；路径遮蔽不意味着允许同名成员合并。
4. 时态索引按仓库、固定版本、索引格式和分析配置隔离，跨层解析还需 Snapshot 身份。现有整数索引仅用于已验证线性历史。分叉、合并、游标查询需沿正确祖先关系，不能取全局小于等于某数的最近记录。索引缺失需重建或返回不完整，不能把缺数据解释成零依赖。

例如项目 `P@42` 声明 `schema_build = 25`（数字），从指定的模式分支起点找到 `S@17`，写入清单 `[P@42, S@17]`。即使随后出现 `S@18` 且同样匹配，重开仍为 `S@17`。结构变更、UID 移动、影响范围和导出兼容性均按这份清单解释。

## 7. 实施顺序与退出条件

| 阶段 | 可交付改动 | 通过条件 |
|---|---|---|
| P0 契约与风险验证 | 盘点现有符号、布局、分配与链接依赖，建立旧客户端样本，不先冻结事务能力位。 | 旧二进制加载新库；C11/C++ 头单独与混合编译；证明版本读写与冲突路径，未证实能力保持关闭。 |
| P1 只读核心 | Context、状态、模块表、Buffer、Arena/View 统一查询与批量 API。 | 现有示例双后端结果等价；借用、越界、空串、无索引、损坏输入、分配失败均有纯 C 用例；稳态 ID 查询无分配。 |
| P2 编辑和编解码 | Builder、Metadata、Codec、Patch、DLT3；既有 v1 封装与新入口共享底层。 | 文本往返与二进制金样；正逆补丁、错基线、旧句柄存活；与[前次基线](language-package-vfs.md)同机对照直接 C++、C 单条、C 批量，分列时间、分配和复制字节。 |
| P3 后端契约 | Repository、Revision、Blob、能力、游标；Local、只读 Pack 和纯 C 模拟后端。 | 替换 Provider 无需改上层；任意键、只读拒写、缺能力、注销中仍持有数据均通过。Local 不能无损承载的 Blob 必须拒绝或升级格式。 |
| P4 外部后端适配 | 通过 Provider 注册表隔离外部 SDK、事件与错误翻译；固定版本读、独立树事务、分支冲突、发布确认。 | 通过 P3 同一套契约测试；本地、远端、断线、重试分别验证；无 CLI 依赖。 |
| P5 Snapshot 与 Package | 多后端快照、VFS、包与 Workspace。依赖 P3，可与 P4 并行。 | 解析后移动 HEAD 不改变结果；混合后端、层缺失、删除遮蔽、同名冲突、清单重放及回收失败验证。 |
| P6 语义与交付 | Temporal、Schema、Compose、影响分析、导出兼容性、Artifact、Live 与 Host 扩展。 | 迁移、分叉与合并历史对比全量重建；发布包离线可读；最小运行时不携带可写 VCS 依赖。 |

每个阶段分别在 Windows、macOS、Linux 走安装后纯 C 消费、静态与动态链接、导出清单、错误路径和可用的内存检测。ABI 冻结以独立客户端替换动态库为准，不能只用同仓重编译证明兼容。若后端尚未达标，先发布已通过的独立模块，不扩大公共契约。
