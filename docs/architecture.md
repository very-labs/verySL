# 02 · 多层功能拆分

> 本文把 verySL 拆成 **6 个纵向层（L0–L5）** 和 **7 个横切面**，并给出依赖规则、
> 模块边界、能力矩阵、一致性等级和落地顺序。目标不是画架构图，而是让每个功能都有唯一归属，
> 让"该不该进 verySL"变成一个可判定问题。
>
> **设计演进说明**：早期版本曾拆为 10 层（L0T/L0B/L1–L8），存在三处结构性张力：
> 1. L0B（Wire）向上依赖 L1 的模型类型；
> 2. 高性能结构 Diff/Delta 缺乏明确归属，且与预序 Arena 下标、Profile 字段号耦合；
> 3. L5（Rule Engine）位于 L6（Graph）之前，但展开规则需要查询图关系。
>
> 本版收口为 **6 层严格单向架构**（见决策 VSL-D044 / D045 / D046）。

---

## 1. 纵向分层

```text
┌──────────────────────────────────────────────────────────────────────┐
│  L5  Host & Tooling      领域后端/资产适配 · CLI · LSP · Formatter    │
├──────────────────────────────────────────────────────────────────────┤
│  L4  Rule Pipeline       R1 Normalize → R2 Preview → R3 Expand       │
│                          → R4 Lower（Graph → Graph + Provenance）    │
├──────────────────────────────────────────────────────────────────────┤
│  L3  Resolve & Graph     作用域/路径/using · 类型与域白名单 · 诊断    │
│                          中性关系图与查询（Node + Edge + Query）      │
├──────────────────────────────────────────────────────────────────────┤
│  L2  Profile (Meta)      自举元模型：Type · Field · Domain · Trait   │
│                          Rule · Overlay/Base 契约（纯数据）           │
├──────────────────────────────────────────────────────────────────────┤
│  L1  Codecs (并列双通道)  Text (.vsl: Lex / Parse / Print / Trivia)   │
│                          Wire (.vslb: mmap / Encode / Decode / Index)│
├──────────────────────────────────────────────────────────────────────┤
│  L0  Core Model & Diff   平坦 Arena · Object/Entry/Container/Mount   │
│                          Merkle 结构哈希 · 按身份对齐的 Diff / Patch  │
└──────────────────────────────────────────────────────────────────────┘
```

### 依赖铁律

**依赖方向严格向下，零向上依赖，零跨层逆流。**

- **L0 是唯一真相源**：定义 `Entry / Container / Mount / Tail / Type / Value / Ref` 的平坦 Arena 模型、确定性子树哈希（Merkle Hash）和结构化 Diff/Patch。不依赖文本语法，不依赖二进制布局，不依赖 Profile。
- **L1 是并列双通道**：Text Codec（`.vsl`）与 Wire Codec（`.vslb`）平级，各自只依赖 L0。文本和二进制是同一 L0 模型的两种编码，不是"主格式/缓存格式"关系。
- **L2 是纯数据契约**：Profile 用 verySL 自身书写（经 L1 载入为 L0 模型），由极小 bootstrap 解释为类型/域/规则表。
- **L3 产出中性图**：合并原词法作用域/路径解析与语义校验，直接构建可查询的中性关系图（Node + Edge）。
- **L4 是图变换管线**：`Graph → Graph` 的分阶段规约（R1–R4），天然具备图查询能力，每次派生附带 Provenance。
- **L5 位于核心边界之外**：Host 与工具链消费下层公开接口，**禁止**将领域概念回渗到 L0–L4。

| 层 | 输入 | 输出 | 不知道什么 |
|---|---|---|---|
| **L0 Core Model & Diff** | 构造调用 / 两个 L0 模型 | 平坦 Arena · 子树哈希 · 结构 Patch | 文本长相、字节布局、名字语义 |
| **L1 Codecs (Text)** | UTF-8 字节流 / L0 模型 | L0 模型 + Span/Trivia / 规范 `.vsl` 文本 | 名字指向什么、类型是什么 |
| **L1 Codecs (Wire)** | `.vslb` 字节流 / L0 模型 | 零拷贝只读 Arena 视图 / 确定性 `.vslb` | 文本空白/注释、Profile 语义 |
| **L2 Profile** | Profile 的 L0 模型 | 类型表 · 域白名单 · 规则表 · Overlay 契约 | 具体用户文档 |
| **L3 Resolve & Graph** | L0 模型 + L2 Profile | 已解析中性图（Node + Edge + Query）+ 诊断 | 如何展开、后端是什么 |
| **L4 Rule Pipeline** | L3 中性图 + L2 规则表 | 规约后的规范图 + Provenance Trace | 具体后端/资产格式 |
| **L5 Host & Tooling** | 任意下层视图 | 后端产物 / 资产读写 / 人机交互 | — |

---

## 2. 各层功能清单

### L0 · Core Model & Diff（模型底座与高速 Diff）

L0 解决两个核心命题：**内存/磁盘同构的平坦表示**，以及**无需语义即可完成的 O(changed) 结构化 Diff**。

| 功能 | 说明 | 验收 |
|---|---|---|
| 平坦 Arena | `Entry / Container / Mount / Tail / Type / Value / Ref` 存于连续数组，32 位索引无指针 | O(1) 随机访问；可零拷贝映射 |
| 不可变快照 | 只读 Arena 视图，支持并发读与 mmap 共享 | 多线程无锁查询 |
| 稳定身份 vs 瞬态下标 | Arena `u32` 下标只作存储寻址；对象逻辑身份由 `scope + ident (+ #ord)` 决定 | 头部插入不破坏逻辑对齐 |
| Merkle 结构哈希 | 每个 Entry/Container 拥有不含 Span 的 64-bit 子树哈希（自底向上确定性计算） | 同结构同哈希；与空白/位置无关 |
| 结构化 Diff | 自顶向下比较两个 L0 模型：哈希相同 O(1) 剪枝；对象按唯一名称对齐，列表元素按全部项的位置寻址，差量匹配可复用未修改子树 | O(changed) 耗时；支持 10 万节点毫秒级 diff |
| 结构化 Patch | 仅针对 L0 结构（`replace / insert / delete / move / set_attr`），目标用**结构路径**定位，不依赖 Profile 字段号 | `apply(A, diff(A, B)) == B` |
| 模型等价 | 忽略 Span/Trivia 的结构深比较（哈希快路径 + 精确校验） | 文本↔VSLB 模型严格相等 |

**为什么 Diff 必须在 L0**：
1. 预序 Arena ID 在文件头部插入一条语句就会整体平移，不能直接作为 Diff/Delta 目标；
2. 把 Diff 和 Merkle 哈希放在 L0，文本修改、二进制增量传输（`DELT`）、版本对比、LSP 增量更新共享同一套机制，且**不依赖 Profile**。

---

### L1 · Codecs（双通道编解码：Text & Wire）

Text 与 Wire 是 L0 模型的两个平级入口，共享同一个 L0 Schema。

#### L1-Text（`.vsl` 文本通道）

| 功能 | 说明 | 验收 |
|---|---|---|
| 编码与词法 | UTF-8，LF；`//` 注释为 trivia；裸/反引号标识符、数字、引号/围栏字符串、连接词 | token 黄金文件 + 非法字节 E0001 |
| 位置与 Trivia | 每 token 带 `(file, offset, len, line)`；注释独立存于 Trivia 表，不污染 L0 语义模型 | 诊断精确到字节；Formatter 可选保留注释 |
| 换行与分隔 | 换行与 `,` 等价，`;` 为别名；仅在 `<...>` 和续行 token 后抑制 | 块/列表/参数共用分隔规则 |
| 增量重扫 | 行首 lexer 状态快照，编辑时从变动行重扫 | 编辑后重扫收敛 |
| 结构解析 | 直接产出 L0 Arena 模型；Entry 级错误恢复，单条失败不影响兄弟 | 全语法覆盖 + 恢复测试 |
| 规范 Printer | L0 模型 → 规范文本的纯函数；`parse(print(m)) == m`，一遍到达定点 | 10k 随机模型定点测试 |
| Formatter | 复用 Printer 规则 + 可选 Trivia 重放 | 不改变 L0 模型哈希 |

**Parser 铁律（VSL-D005）**：不读 Profile、不解析名字、不判断 `.X` 是成员还是枚举、不判断 `Name {}` 是节点还是记录、不按域分叉。

#### L1-Wire（`.vslb` 二进制通道）

| 功能 | 说明 | 验收 |
|---|---|---|
| 零拷贝解码 | mmap/读入 → 校验 header → 直接暴露只读 L0 Arena 视图，不经 parser | O(1) 打开；随机访问 O(1) |
| 确定性编码 | L0 模型 → 平坦 Arena + 排序去重字符串表 + `CHLD` + 可选 `HASH` | 同一 L0 模型 → 逐字节相同 |
| 双 Profile | `full`（含 `SPAN`/`SRCE`）/ `wire`（紧凑，无源码信息） | 满足工具与运行时不同预算 |
| 地址索引 | 可选 `INDX`（排序数组/哈希表）：源级路径 → `EntryId` | O(log n) / O(1) 定位 |
| 结构增量 | 可选 `DELT`：直接序列化 L0 的结构化 Patch（以 `base_hash` 校验） | O(changed) 增量更新，不依赖 L2 Profile |
| 前向兼容 | magic + version + feature bits + 8 字节对齐 section | 未知 section 按长度跳过 |

完整字节布局见 [wire-format.md](wire-format.md)。

---

### L2 · Profile（元模型与领域扩展层）

verySL 的所有领域语义全部收口在 L2 Profile，**新增领域 = 新增 Profile 数据，不改 L0/L1**。Profile 本身用 verySL 书写（自举）。

| 概念 | 作用 | 关键字段 |
|---|---|---|
| `Profile` | 一组类型/域/规则的版本化集合 | name, version, imports |
| `Namespace` | 地址树上的挂载点 | path, source |
| `Type` | 名义类型 / 记录 / 别名 / 序列 / 应用（含元信息分类） | name, base, fields, domain, open, merge |
| `Field` | 类型或节点的成员/端口 | name, type, direction, optional, default |
| `Domain` | 一个块位置允许哪些连接词 | allows, ordered, itemType |
| `Trait` | 类型/节点的事实标签（pure/latent/…） | name, implications |
| `Rule` | 校验、展开或降级规则声明 | id, stage, match, guard, emit |
| `Overlay` | 值级原型/差量合并契约（如 CDO / 模板实例） | baseField, mergePolicy |
| `Provenance` | 派生来源契约 | originSpan, ruleId, chain |

**Bootstrap 约束**：
1. 极小：内建元概念不超过 10 个，内建字段可逐条枚举；
2. 零代码执行：Profile 是纯声明数据，不得执行任意宿主代码；
3. 可裁剪：只做 C0/C1/C1W 的实现可以完全不加载 L2。

---

### L3 · Resolve & Graph（解析、校验与中性关系图）

把原"地址/作用域"、"语义校验"与"中性图构建"收拢为同一层的有序 Pass，避免重复建树，并让图查询在规则引擎之前就绪。

| 子阶段 | 功能 | 诊断族 |
|---|---|---|
| **Pass 1 · Scope & Address** | 嵌套作用域树（块即作用域，不设 `scope` 关键字）；`package` / `using`；相对引用（裸名 / `.X` / `..X`）、绝对路径 `/A/B.C`、序号 `#N`；持久地址树 | E2xxx |
| **Pass 2 · Bind & Merge** | 引用解析（含 `#[!ref]`）；同名/同类型 decorator 按 L2 Type `merge` 合并；Type 继承链与环检测；可选值级 Overlay 差量解析 | E2xxx / E3xxx |
| **Pass 3 · Validate** | 域连接词白名单；类型相容性；方向约束（`#[in]/#[out]/#[ref]`）；可插拔规则注册表（优先级 + 热卸载）；区分"源级必需"与"规则展开后可补" | E3xxx |
| **Pass 4 · Graph Build** | 构建中性关系图 `Graph { nodes, edges, namespaces, index }`；提供邻接、上游/下游、路径、拓扑排序、环检测查询 | E4xxx |

诊断编号分族保持稳定：

```text
E0xxx  L1 词法 / 编码 / 二进制格式
E1xxx  L1 语法 / 结构错误
E2xxx  L3 地址 / 作用域 / 引用解析
E3xxx  L3 类型 / 域白名单 / 合并冲突 / 约束
E4xxx  L3 图关系 / 环检测
E5xxx  L2 Profile / 自举
W1xxx  警告（不影响产物）
```

**不放进 L3 Graph**：exec 引脚、Blueprint 节点类、资产路径、引擎序列化尾块——这些属于 L5 Host。

---

### L4 · Rule Pipeline（分阶段规则引擎）

以 **L3 中性图** 为输入，执行四阶段 `Graph → Graph` 规约：

| 阶段 | 名称 | 输入 | 输出 | 典型用途 |
|---|---|---|---|---|
| **R1** | Normalize | L3 中性图 | 去糖后的等价图 | 语法糖消解、默认基底补齐 |
| **R2** | Preview | 图 + 上下文 | 动态表面（端口/成员/标题） | LSP 补全、悬浮提示、源级校验 |
| **R3** | Expand | 图 + Preview | 结构展开图（派生节点与边） | 高阶 node 展开、隐式结构合成 |
| **R4** | Lower | 展开图 | 面向目标约束的规范图 | 为 L5 Host 准备低阶等价图 |

规则求值的四条硬约束：
- **等价**：规约前后类型语义、关系语义、effect 边界不变。
- **可追踪**：每个派生节点/边携带一等 `Provenance { rule_id, origin_span, chain }`。
- **确定性**：同一输入图 + 同一 Profile 版本 → 确定输出（与哈希遍历序无关）。
- **可插拔策略，不改真相**：扩展插件通过规则钩子注册展开/降级策略，不得篡改 L2 冻结的类型契约。

---

### L5 · Host & Tooling（宿主边界与交互工具）

L5 在 verySL 核心之外，通过稳定的只读接口消费 L0–L4。

#### Host 边界（领域适配）

核心只向 Host 暴露三个接口：
1. `Model`（L0）与 `Graph`（L3/L4）只读视图及 Diff/Patch API；
2. 规则与校验扩展注册接口（L2/L3/L4）；
3. 诊断与 Provenance 回传接口。

Host 负责：后端代码生成（WASM / Blueprint / LLVM 等）、资产导入导出（UE / uasset / utxt 等）、运行时执行。**严禁 Host 反向污染 L0–L4。**

对 C / FFI / 多语言宿主，L5 另外提供稳定 C ABI v1：

- `verySL::vsl_c`：静态库；
- `verySL::vsl_c_shared`：共享库（`SOVERSION 1`）；
- `find_package(verySL)` 与独立 C 消费者测试覆盖 static/shared 链接、Host demo、VSLB/VSLD/遍历。

#### Tooling（通用工具链）

| 工具 | 依赖层 | 说明 |
|---|---|---|
| `vsl fmt` | L0–L1(Text) | 规范化打印（保持模型哈希不变） |
| `vsl pack / unpack` | L0–L1(Text+Wire) | `.vsl` ↔ `.vslb` 无损互转 |
| `vsl diff / patch` | L0–L1 | 高性能结构化 diff 与 patch（支持 `.vsl` 和 `.vslb`） |
| `vsl check / eval` | L0–L3 | 解析 + Profile 校验 + 诊断 / `${ref}` 求值 |
| `vsl hash` | L0 | XXH3-64 Merkle 模型哈希 |
| `vsl lower` | L0–L4 | R4 lowered IR 导出 |
| `vsl graph` | L0–L4 | 关系图导出（DOT / JSON / AI summary） |
| LSP / Document RPC | L0–L4 | 补全/跳转/悬浮/诊断；增量重扫 + Patch 会话 |
| C ABI / FFI | L0–L5 | `vsl_c` / `vsl_c_shared`，供 C / 宿主语言 / 原生宿主嵌入 |
| VersionStore | L5 | `vsl_vcs`：revision（自增 id + vcs_ref）、CAS、file history、provider registry |
| 可选上层扩展 | L5 外 | `ue/VerySL/ue_asset`、`extensions/detail_schema`，通过 `VSL_BUILD_EXTENSIONS` 启用，不进入核心 `install()` |
| Conformance Runner | L0–L4 | 黄金文件 + 定点 + VSLB 确定性 + Diff 往返测试 |

---

## 3. 能力矩阵：功能 → 层

| # | 能力 | 层 | 状态目标 |
|---|---|---|---|
| 1 | 平坦 Arena 模型（Entry/Container/Mount） | L0 | ✅ 规范+原型 |
| 2 | Merkle 子树结构哈希 | L0 | ✅ C1W（C++/原型） |
| 3 | 按身份对齐的结构 Diff / Patch | L0 | ✅ C1W（C++/原型） |
| 4 | UTF-8 / 注释 Trivia / 反引号 / 围栏字符串 | L1-Text | ✅ 规范+原型 |
| 5 | 结构 Parser + Entry 级恢复 | L1-Text | ✅ 规范+原型 |
| 6 | 规范 Printer + 定点律 | L1-Text | ✅ 规范+原型 |
| 7 | 增量行级重扫快照 | L1-Text | ✅ C1W（`rescan_from_line` + move 前缀复用） |
| 8 | VSLB 确定性编解码（文本↔二进制相等） | L1-Wire | ✅ 规范+原型 |
| 9 | VSLB mmap 零拷贝 / `HASH` / `INDX` / `DELT` / `SPAN` / `SRCE` | L1-Wire | ✅ 全部（`VslbView` + `IDX1`/`IDX2` + `SPN1` + `SRCE`） |
| 10 | Profile 元模型格式与自举加载 | L2 | ✅ C2（`ProfileLoader` + 自举测试） |
| 11 | 作用域树 / `package` / `using` / 路径解析 | L3 | ✅ C3 |
| 12 | 域白名单 / 类型检查 / 合并冲突 / Overlay | L3 | ✅ C3（含 Overlay 物化） |
| 13 | 中性关系图构建 / 查询 / 环检测 | L3 | ✅ C3 |
| 14 | 规则引擎 R1–R4 + Provenance | L4 | ✅ C4 |
| 15 | CLI（fmt/pack/diff/check/graph/eval/patch/lower/lsp） | L5 | ✅ C5（`vsl` CLI） |
| 16 | LSP / Document JSON-RPC | L5 | ✅ C5（LineIndex / completions_at / stdio + async cancel / semanticTokens / references / rename / workspace symbol） |
| 17 | 领域后端与资产投影（UE / 外部 Host） | L5 Host | ✅ Host SDK/C5 测试；UE 适配在 `ue/VerySL/ue_asset` |
| 18 | 稳定 C ABI v1（static + shared）与 `find_package` | L5 | ✅ C5（C ABI consumer + Host demo） |
| 19 | 可选 Detail 呈现 Schema | L5 外 | ✅ `extensions/detail_schema`（可选构建/测试） |

---

## 4. 一致性等级（Conformance）

实现必须声明所达等级，且每个等级都有自动化验收测试：

| 等级 | 名称 | 覆盖层 | 必须做到 | 可以不做 |
|---|---|---|---|---|
| **C0** | Structural | L0 + L1-Text | 词法 + 解析 → L0 模型 + 诊断定位 | Printer、Wire、Diff、语义 |
| **C1** | Canonical | L0 + L1-Text | C0 + 规范 Printer + 定点律 + 值规范化 | Wire、Diff、语义 |
| **C1W** | Wire & Diff | L0 + L1 | C1 + VSLB 确定性编解码 + Merkle 哈希 + 结构 Diff/Patch 往返 | Profile、语义 |
| **C2** | Profiled | L0–L3 | C1W + Profile 加载 + 作用域/路径/类型/域白名单 | 图查询、规则 |
| **C3** | Relational | L0–L3 | C2 + 中性关系图 + 查询 + 图级诊断 | 规则引擎 |
| **C4** | Ruleful | L0–L4 | C3 + R1–R4 规约 + Provenance 可回指 | 后端 |
| **C5** | Hosted | L0–L5 | C4 + 至少一个 Host 端到端产物 | — |

**工程价值**：达到 **C1W** 即可作为"高性能结构化语言 + 零拷贝二进制 + 毫秒级结构 Diff"独立交付给上层项目使用，不必等待整个规则引擎完成。

---

## 5. 横切面

| 横切面 | 贯穿层 | 规则 |
|---|---|---|
| 位置与 Span | L0–L4 | 每个模型实体可回指 `(file, offset, len, line)`；wire 模式可裁剪为 0 |
| 诊断 | L1–L4 | 稳定错误码 + 层归属 + Span + 修复建议 |
| 确定性 | L0/L1/L4 | 同一输入 → 同一哈希/同一字节/同一输出，禁止依赖哈希表遍历序 |
| 身份与 Diff | L0–L1 | 存储下标（`u32`）与逻辑身份（路径/ident）分离；Patch 独立于 Profile |
| Provenance | L4–L5 | 派生节点/边必须带 `rule_id` + `origin_span` |
| 版本 | L1/L2 | 文本规范版本、VSLB 版本、Profile 版本独立演进，可并存 |
| 安全 | L1/L2 | 核心不做代码执行；Profile 不能调用任意宿主代码 |

---

## 6. 仓库模块布局（建议）

```text
src/
  model/           L0 · Core Model & Diff
    arena/         Entry / Container / Mount / Tail / Type / Value / Ref
    hash/          Merkle 64-bit structural hash
    diff/          identity-aligned tree diff & structural patch
  codec/           L1 · Codecs（Text 与 Wire 并列，互不依赖）
    text/          tokenizer, trivia, parser, canonical printer, formatter
    wire/          VSLB encoder/decoder, mmap view, STRT/HASH/INDX/DELT
  profile/         L2 · Profile (Meta)
    bootstrap/     极小内建元模型
    loader/        Profile L0 模型 → 类型/域/规则/Overlay 表
  sema/            L3 · Resolve & Graph
    scope/         package / using / 作用域树 / 路径解析
    check/         域白名单 / 类型检查 / 合并策略 / 校验注册表 / 诊断
    graph/         中性关系图（Node + Edge + 邻接/路径/环查询）
  rules/           L4 · Rule Pipeline
    engine/        R1 Normalize / R2 Preview / R3 Expand / R4 Lower
    provenance/    派生链与源位置追踪
  tools/           L5 · Tooling
    cli/           fmt / pack / unpack / diff / patch / check / graph
    lsp/           增量文档会话与语言服务
  host/            L5 · Host SDK（仅暴露接口契约；具体 Host 在外部仓库）
tests/
  conformance/     C0–C4 黄金文件（token / ast / print / diag / vslb / diff）
  fixedpoint/      随机模型 → 打印 → 解析 → 打印 / VSLB 往返 / Patch 往返
  fixtures/        多领域 Profile 与文档样例
```

---

## 7. 落地顺序（里程碑）

| 里程碑 | 交付 | 验收（等级） | 依赖 |
|---|---|---|---|
| **M0** | 规范收口（v0.7 并入主规范）+ EBNF + 样例 | 样例全覆盖 + 原型同步 | — |
| **M1** | L0 Arena + L1-Text Lexer/Parser | token/AST 黄金文件 + 恢复（**C0**） | M0 |
| **M2** | L1-Text Printer/Formatter + L0 Merkle Hash | 10k 随机模型定点律（**C1**） | M1 |
| **M3** | L1-Wire VSLB + L0 结构 Diff/Patch | 确定性字节 + mmap 零拷贝 + Patch 往返（**C1W**） | M2 |
| **M4** | L2 Profile Bootstrap + Loader | 自举 Profile 可加载 | M2 |
| **M5** | L3 Scope/Resolve + 域白名单 + 类型检查 | 诊断快照（**C2**） | M4 |
| **M6** | L3 中性关系图 + 查询 + 环检测 | 图查询与环检测用例（**C3**） | M5 |
| **M7** | L4 Rule Pipeline（R1–R4 + Provenance） | 高阶展开等价与回指验证（**C4**） | M6 |
| **M8** | L5 CLI + LSP / Document RPC | 编辑器与命令行全流程可用 | M3/M6 |
| **M9** | 首个外部 Host 接入 | 端到端闭环（**C5**） | M7 |

---

## 8. 功能归属判定树

新增一个能力时，按顺序问：

```text
1. 它只和"内存结构 / 子树哈希 / 结构 Diff & Patch"有关？  → L0
2. 它只和"文本语法 / 打印 / 注释 Trivia"有关？           → L1-Text
3. 它只和"二进制布局 / 零拷贝 / 索引 / 增量编码"有关？    → L1-Wire
4. 它是"某个域里有哪些类型 / 字段 / 域白名单 / 契约"？    → L2（写 Profile，不改核心）
5. 它是"名字指向哪里 / 文档是否合法 / 节点间关系查询"？   → L3
6. 它是"高阶结构如何展开 / 规约成低阶等价图"？           → L4
7. 它是"图如何变成某个后端或资产格式"？                  → L5 Host（外部）
8. 它是"人或工具如何编辑 / 查看 / 对比"？                → L5 Tooling
```

任何一步答"是"就停；**答不上来，说明它还不该做**。
