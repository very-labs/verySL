# 07 · VSLB：verySL 二进制线格式 v0

> VSLB = **verySL Binary**。它位于 **L1-Wire**，与 L1-Text（`.vsl`）平级，直接编码 **L0 Core Model**。
> 它不是文本语法的替代，也不是缓存格式；文本和二进制是同一 L0 模型的两个一等投影。
>
> 设计目标：**平坦、零拷贝、确定性、可随机访问、高速结构 Diff 与增量**。
> 本文是规范性设计；实现可以只做 full profile 的非零拷贝版本（C1W）。
>
> **参考原型**：`prototype/vslb.py` 用同一套 arena/字符串表/CHLD 思路验证 v0.3 模型契约，
> 但记录布局更简单（例如 Entry 8×u32、Type 8×u32），**不保证与本文的优化记录逐字节兼容**；
> 它不是性能实现，也不含 span/source/hash/index/delta。
> [元信息语法](metadata.md)把挂载与声明分开：`#[...]`、`#[!Name]` 使用 `MOUN`，
> `!Name = [...]`、`!0 = [...]` 使用独立的 `META` 声明表，不进入普通对象树。

---

## 1. 为什么要放在底层

文本适合人写、AI 读、diff、review；二进制适合：

- 大文档的加载（mmap + O(1) 打开）；
- 编辑器/LSP 的随机访问（按 `EntryId` 取记录，不遍历树）；
- 增量编辑（只改变更记录，不重编码全文）；
- 跨进程/跨语言交换（无 parser、无字符串格式化）；
- 确定性缓存（同一模型 → 同一字节，可做内容寻址）。

如果序列化是"文本解析完再另建一棵树"，上面四条都做不到：
解析成本仍在，内存翻倍，随机访问要建索引，增量要重建整棵树。
所以 VSLB 必须是**模型的底层表示**，文本 parser 直接产出可编码的 arena，
二进制 decoder 直接产出同一 arena 的只读视图。

---

## 2. 设计原则

| # | 原则 | 含义 |
|---|---|---|
| P1 | **Model-first** | VSLB 编码模型，不编码 token/AST 中间态 |
| P2 | **Flat arena** | 所有实体在平坦数组里，32 位 ID，无指针 |
| P3 | **Zero-copy** | 字符串/源码/span 是 buffer 切片，解码不复制 |
| P4 | **Deterministic** | 同一模型 → 同一字节序列；与机器/哈希序无关 |
| P5 | **Versioned** | magic + version + feature bits + section 长度 |
| P6 | **Forward-compatible** | 未知 section 按长度跳过；未知 feature 位拒绝或降级 |
| P7 | **Two profiles** | `full`（含 span/source）/ `wire`（紧凑，无 span/source） |
| P8 | **Incremental** | 可选 delta section；基础模型 + 变更集 |
| P9 | **No hidden semantics** | 二进制不携带 parser/printer 的隐含规则；所有语义由 Profile 解析 |
| P10 | **Local IDs** | 编码器按规范遍历重新分配 ID；不能用源 Model 的 ID 访问编码结果 |

---

## 3. 字节布局

### 3.1 头部（32 字节，小端）

```text
offset size field
0      4    magic       = "VSLB"
4      2    version     = 0
6      2    header_len  = 32
8      4    flags       bit0 has_source, bit1 has_spans, bit2 has_index, bit3 has_delta,
                        bit4 has_hashes, bit5 aligned_arrays, bit6 position_index
12     2    section_cnt
14     2    reserved    = 0
16     8    total_size
24     8    model_hash  （可选；0 = 未计算）
```

- `version` 是**主版本**。可选的 `META` 由 section 表识别，不增加版本号或 feature bit。
- `model_hash` 是确定性哈希（标准 **XXH3-64**，域分离 Merkle 树），用于缓存键、增量重算与 delta base。
- `total_size` 允许流式写入时先占位、最后回填。

### 3.2 Section 表

头部之后是 `section_cnt` 个 16 字节的 section header：

```text
offset size field
0      4    tag        fourcc
4      4    flags
8      4    offset     绝对偏移（u32；v0 文件上限 4 GiB）
12     4    length
```

16 字节。v0 用 u32 偏移换取紧凑；超过 4 GiB 的文档应分片或升级到 u64 的下一版本。

- Section 数据默认按 8 字节对齐；设置 `aligned_arrays` 时按 16 字节对齐。padding 必须为零。
- 未知 tag：按 `length` 跳过（P6）。
- 同一 tag 不得重复（除非该 tag 定义为可重复；v0 没有可重复 tag）。

### 3.3 Section tag 表

| tag | 名称 | 必需 | 内容 |
|---|---|---|---|
| `STRT` | String table | 是 | 去重 UTF-8 字符串 |
| `ENTR` | Entry arena | 是 | 32B × N |
| `CONT` | Container arena | 是 | 16B × N |
| `TAIL` | Tail arena | 是 | 32B × N |
| `MOUN` | Mount arena | 是 | 16B × N |
| `TYPE` | Type arena | 是 | 32B × N |
| `VALU` | Value arena | 是 | 16B × N |
| `REFS` | Ref + Part arenas | 是 | count + 16B × N + count + 16B × M |
| `CHLD` | 子索引数组 | 是 | u32 × N |
| `SPAN` | Span arena + per-arena span ids | full 可选 | 见 §4.9 |
| `SRCE` | 源码 blob | 可选 | UTF-8 |
| `FNAM` | 源文件名 | 可选 | 多文件名按索引顺序排列，每项以 NUL 结尾 |
| `HASH` | Merkle 子树哈希 | 可选 | u64 × (Entry + Container)，用于 O(changed) 结构 diff 剪枝 |
| `INDX` | 地址索引 | 可选 | 见 §7 |
| `DELT` | 结构化增量 | 可选 | L0 结构 Patch（路径定位，不依赖 Profile），见 §8 |
| `ROOT` | 文档根 | 是 | package + usings + entries |
| `META` | 元信息声明 | 有声明时必需 | u32 count + count 个 u32 EntryId |
| `PROF` | Profile 标识 | 可选 | name/version/hash |

`full` profile：`has_spans=1`，可带 `SRCE`；`wire` profile：`has_spans=0`，无 `SPAN`/`SRCE`。

`ROOT` 记录（32 字节）：

```text
0  4  package   RefId (0 = none)
4  4  usings    CHLD offset
8  4  using_count
12 4  entries   CHLD offset
16 4  entry_count
20 4  package_mounts  CHLD offset
24 4  package_mount_count
28 4  reserved = 0
```

### 3.4 元信息声明表（`META`）

```text
META:
0  4  count
4 ... declarations[count]   // u32 EntryId，按声明顺序
```

`META` 直接存放本文件中 `ENTR` 的 ID，不是 `CHLD` 偏移。每条声明复用 Entry 记录，`head` 指向声明名，`mounts` 按顺序保存右侧列表；没有参数、类型实参或 tail。声明不计入 `ROOT.entry_count`，不占普通名字、匿名序号或 `INDX` 地址。引用保存符号而非目标 EntryId，因此可前向引用，不需要展开或复制声明。

```vsl
#[!Health, ReadOnly]
Health = 100

!Health = [!0, Range{ min = 0, max = 100 }]
!0 = [Doc{ text = "生命值" }]
```

上例只有一个普通根 `Health`。`META` 记录两个声明 `!Health` 和 `!0`。数字 `0` 是元信息符号，不是空 ID 或普通匿名对象 `#0`。本地名和数字编号在文件内解析；跨文件引用须显式写出绝对路径，如 `#[!/shared/ui/theme]`。

无声明时省略 `META`。仅能跳过未知 section 的旧读取器不能保证保留声明，不能用于含声明文档的无损重写。对应的 `vsl-model/1` JSON 在根对象使用可选的 `metadataDecls` 数组，每项按 Entry 编码；普通根仍在 `entries` 中。

---

## 4. 实体 arena

所有 ID 是 `u32`，0 保留为 null；实体数组下标从 0 开始，ID 0 永远不是有效实体。
文本 parser 按**预序**（先 Entry，再 head/params/tail/mounts/children）分配 ID；
二进制编码必须保持同一顺序，保证 `model_hash` 稳定。

记录为定长小端；各 arena 第 0 项为 null sentinel，section 的 count 不含 null。

### 4.1 Entry（32 字节 / 8×u32）

```text
0  4  head           RefId (0 = none)
4  4  typeargs_off   offset into CHLD
8  4  typeargs_cnt
12 4  params         ContainerId (0 = none)
16 4  tail           TailId (0 = none)
20 4  mounts_off     offset into CHLD
24 4  mounts_cnt
28 4  reserved       = 0
```

- `head` 是 RefId；`head` 为 0 且 `tail` 为 0 且 `mounts` 为 0 是非法 Entry。
- `typeargs` 与 `mounts` 共用 `CHLD` 的 u32 数组；offset/count 指向同一数组的不同段。
- 记录不内嵌 span；可选 `SPAN` section 按 Entry 顺序给出 SpanId。

### 4.2 Container（16 字节 / 4×u32）

```text
0  4  kind_role   kind (0=brace 1=bracket 2=paren) | role<<8
                 role: 0=block 1=object 2=list 3=params 4=bag
4  4  entries_off  offset into CHLD
8  4  entries_cnt
12 4  reserved     = 0
```

- 记录不内嵌 span；`SPAN` section 按 Container 顺序给出 SpanId。

### 4.3 Tail（32 字节 / 8×u32）

```text
0  4  kind   0=typed 1=bind 2=in 3=out 4=inout 5=body 6=bare
4  4  a      TypeId / ValueId / RefId / ContainerId / targets offset
8  4  b      init TailId / targets count / block ContainerId
12 4  c      block ContainerId
16 4  reserved
20 4  reserved
24 4  reserved
28 4  reserved
```

- `typed`: `a` = TypeId，`b` = init TailId（0 = 无 init）。
- `bind` / `in` / `bare`: `a` = ValueId（`bare` 可能是 Container 包装的 Value）。
- `out`: `a` = targets offset，`b` = targets count，`c` = block ContainerId（0 = 无）。
- `inout`: `a` = RefId。
- `body`: `a` = ContainerId（`=>` 的 block）。

### 4.4 Mount（16 字节 / 4×u32）

```text
0  4  path      RefId（0 = 匿名对象 `#[{...}]`；否则为分类或引用路径）
4  4  flags     bit0 is_ref; bits1-2 payload_kind (0 none, 1 value, 2 container, 3 mount)
8  4  payload   ValueId / ContainerId / MountId
12 4  reserved  = 0
```

- `#[Tag, !Name, Doc{ text = "标题" }]` 依次编码为三条 Mount。列表括号不另外编码，不得将引用和内联项重新排序。
- `#[!Name]` 编码为一条 `is_ref=1` 的 Mount，`payload_kind=0` 且 `payload=0`。引用不能带载荷。
- `#[Tag]` 无载荷，`#[Tag(value)]` 使用 ValueId，`#[Tag{...}]`、`#[Tag[...]]` 和 `#[{...}]` 使用 ContainerId。
- 记录不内嵌 span；`SPAN` section 按 Mount 顺序给出 SpanId。

### 4.5 Value（16 字节 / 4×u32）

```text
0  4  kind   0=null 1=int 2=float 3=string 4=nan 5=inf 6=neginf
             7=ref 8=container 9=mount 10=entry(app) 11=eval(${ref}) 12=dataref
4  4  lo     int64 低 32 位 / double 低 32 位 / u32 id / CHLD offset
8  4  hi     int64 高 32 位 / double 高 32 位 / CHLD count
12 4  reserved = 0
```

- `int`: `lo|hi` 是 i64 原值。
- `float`: `lo|hi` 是 IEEE754 double 的 bit 模式。
- `string`: `lo` 是 StringId。
- `ref/container/mount/entry`: `lo` 是 ID。
- `eval`: `lo` 是 RefId（`${ref}` 保形，不求值）。
- `dataref`: `lo` 指向 `CHLD` 中连续四项，`hi` 固定为 4。依次为定位符 StringId、参数 ContainerId、摘要算法 StringId 和摘要值 StringId。参数必须为圆括号容器，缺省参数、算法或摘要记 0。引用和对应 Value 共用 SpanId；不读取引用指向的数据。

### 4.6 Type（32 字节 / 8×u32）

```text
0  4  kind   0=named 1=seq 2=apply 3=columns 4=function
4  4  a      RefId / elem TypeId / base TypeId / elem TypeId / params offset
8  4  b      length / args offset / names offset / params count
12 4  c      args count / names count / ret TypeId
16 4  reserved
20 4  reserved
24 4  reserved
28 4  reserved
```

- `named`: `a` = RefId。
- `seq`: `a` = elem TypeId，`b` = length（0 = 无锚）。
- `apply`: `a` = base TypeId，`b` = args offset，`c` = args count。
- `columns`: `a` = elem TypeId，`b` = names offset，`c` = names count（StringId 数组）。
- `function`: `a` = params offset，`b` = params count，`c` = ret TypeId。

### 4.7 Ref / Part

Ref（16 字节 / 4×u32）：

```text
0  4  scope   0=none 1='/' 2='.' 3='..' 4='./' 5='../'
4  4  parts_off  offset into PART arena
8  4  parts_cnt
12 4  up_levels  >=1 for scope=5 (`../`, `../../` ...)
```

Part（16 字节 / 4×u32）：

```text
0  4  sepq     sep (0=first 1='/' 2='.'); bit8 = quoted
4  4  name     StringId (0 = anonymous `#N`)
8  4  ordinal  0xffffffff=none / #N
12 4  reserved = 0
```

- `Ref` 的 parts 是 PART 数组下标；第 0 个 part 的 `sep` 必须为 0。
- `#N` 列表位置段用 `name=0 + ordinal=N` 表示。
- 记录不内嵌 span；`SPAN` section 按 Ref 顺序给出 SpanId。

### 4.8 CHLD 数组

`CHLD` 是一段 `u32` 数组。以下变长列表通过 `(offset, count)` 引用：

- Entry 的 `typeargs`：`offset` + `typearg_count`。
- Entry 的 `mounts`：`offset` + `mount_count`。
- Container 的 `entries`：`offset` + `entry_count`。
- Tail 的 out targets：`offset` + `count`。
- Type 的 apply/columns/function：`offset` + `count`。
- Value 的数据引用：`offset` + `4`。
- ROOT 的 usings / entries：`offset` + `count`。

**约定**：offset 是 `CHLD` 数组下标，count 独立存放在引用方；段与段之间不要求对齐。

### 4.9 Span（16 字节）与 `SPAN` section

Span 记录：

```text
0  4  file   u32（单文件为 0）
4  4  offset 字节偏移
8  4  length 字节长度
12 4  line   1 基行号
```

`SPAN` section 只在 `full` profile 出现（flag bit1）：

```text
0  4  magic = "SPN1"
4  4  span_count            （含 index 0 null span）
8  4  entry_count
12 4  container_count
16 4  tail_count
20 4  type_count
24 4  value_count
28 4  ref_count
32 4  mount_count
36 4  reserved
40 ... spans[span_count] 16B each
...   entry_span_ids[entry_count]       u32 each
...   container_span_ids[container_count]
...   tail_span_ids[tail_count]
...   type_span_ids[type_count]
...   value_span_ids[value_count]
...   ref_span_ids[ref_count]
...   mount_span_ids[mount_count]
```

- 数组按 arena 顺序（1..N，不含 null）给出 SpanId；0 = 无 span。
- 列号不存，按需从 `SRCE` + offset 反查。
- `SRCE` 是原始 UTF-8 blob；没有 `SRCE` 时 span 的 offset 仍可保留，但无法反查文本。

---

## 5. 字符串表

```text
STRT:
0  4  count
4  8  blob_len
12 4  offsets[count]   // 相对 blob 起点
...   blob             // UTF-8，无 NUL
```

- 字符串 0 **必须**是空串（offset 0, len 0），作为 null 名/空名。
- 字符串去重；顺序为**字节序升序**（lexicographic），保证不同编码器产出相同表。
- 解码时 `(offset, next_offset)` 得到切片；不需要 NUL，不需要复制。
- 名字比较可以用 StringId 比较（O(1)），也可以用切片 memcmp。
- 字符串表不存长度数组；长度 = `offsets[i+1] - offsets[i]`，最后一个是 `blob_len`。

---

## 6. 源码与 span

- `SRCE` 存原始 UTF-8（当前实现单文件，file=0）；section 内容是裸字节，长度由 section header 给出。
- `SPAN` 存 Span 记录 + 各 arena 的 SpanId 数组；见 §4.9。
- `full` profile：`has_source=1` / `has_spans=1`；`wire` profile 没有 `SPAN`/`SRCE`。
- 文本 parser 填 Entry/Container/Ref/Mount/Tail/Type/Value 的 span；没有 span 的实体为 0。
- 解码器遇到 `span=0` 必须容忍（错误信息退化为"未知位置"）。

---

## 7. 索引（`INDX`，可选）

`INDX` 用于按规范化地址查 Entry，避免每次全树扫描。两种布局，二选一：

### 7.1 排序数组（`IDX1`，默认）

```text
INDX:
0  4  magic = "IDX1"
4  4  count
8  4  reserved = 0
12 ... pairs[count]  // 每个 8 字节：(addr_string_id32, entry_id32)
```

- pairs 按地址字符串字节序升序排序；O(log n) 二分。
- 地址由 `package` + 嵌套路径生成；根与对象按名称，列表按全体元素的零基 `#N` 位置。参数与挂载内容不参与对象寻址。带索引时设置 bit6；旧索引不可直接用于 View，需先按旧语义确认引用并重新编码。
- 地址字符串只在请求 `INDX` 时加入 `STRT`，普通 `wire` profile 的字节不变。
- `VslbView::find_entry(address)` 直接二分返回 EntryId（0 = 未找到）。

### 7.2 开放寻址哈希（`IDX2`，可选加速）

```text
INDX:
0  4  magic = "IDX2"
4  4  capacity    // 2 的幂
8  4  count
12 4  reserved = 0
16 ... slots[capacity]  // 每个 12 字节：(hash32, addr_string_id32, entry_id32)
```

- 空槽 `entry_id=0`；装载因子 ≤ 0.7。
- hash = FNV-1a 32（固定实现，跨平台稳定）。
- 线性探测；hash 相同再比较 `addr_string_id` 的字符串确认。
- 插入顺序按排序后的地址对，保证确定性字节。
- O(1) 平均查找；代价是 capacity 的 12B 槽位开销。

**为什么默认是 `IDX1`**：VSLB 是静态只读、mmap 友好的格式，排序数组确定性强、可流式、可二分，且没有 capacity/装载因子/探测顺序的额外规则；哈希表作为超大文档的可选加速。

`VslbView::find_entry` 自动识别 `IDX1` / `IDX2`；`EncodeOptions::index_kind` 选择布局，CLI 用 `vsl pack --full --hash-index`。

```text
IDX1 | count=3 | reserved
     | (sid("/demo/full/Health"), 1)
     | (sid("/demo/full/Panel"), 2)
     | (sid("/demo/full/Panel/Title"), 3)
```

---

## 8. 结构化 Diff 与增量（`HASH` / `DELT`，可选）

高性能结构 diff 是 L0 Core Model 的一等能力（VSL-D045）。`HASH` 与 `DELT` 只依赖 L0 结构模型，
**严禁反向依赖 L2 Profile**。

### 8.1 Merkle 子树哈希（`HASH`）

```text
HASH:
0  4  magic = "HSH1"
4  4  entry_count
8  4  container_count
12 4  reserved
...   entry_hashes[entry_count]          // u64，与 ENTR 一一对应
...   container_hashes[container_count]  // u64，与 CONT 一一对应
```

- 每个哈希均为不含 `SPAN`/`SRCE` 的确定性 64-bit 结构哈希（自底向上计算）。
- 比较两个 `.vslb` 文档时，mmap 打开 `HASH` 即可 O(1) 剪枝所有未变子树，只在哈希不同的分支上按 `ident` 对齐下钻，实现 O(changed) diff。

### 8.2 结构化增量（`DELT`）

位置寻址使用新的 magic，拒绝旧 `DLT8` 和 `DLT9`，应先同步新基线。当前独立 Patch 流由 `encode_patch` 根据 **`payload_arena` 是否包含元信息声明**选择格式，而不是看原文有没有挂载。无声明写 `DLTA`；有声明写 `DLTB`。两者都先写 magic、基础和目标哈希、字符串表、操作序列和 `raw_arena`。`DLTB` 在 `raw_arena` 之后、`shared_tails` 之前插入 `u32 count` 和 `count` 个 `u32 EntryId`。这些 ID 只索引补丁自身的 arena，不是基础文档的 ID；此处没有 VSLB section header。`DLTA` 不写该段，连空计数也不写。

若 `raw_arena` 的值表含 `dataref`，在其 using 表后写 `u32 count` 和按原 ID 顺序排列的 `count` 组四项记录（字段顺序见 §4.5，不含 0 号哨兵）。值的载荷仍是这个 arena 内的引用 ID。值表不含数据引用时不写这段。紧凑差量不能用标量槽传输数据引用的局部 ID；变更引用时使用容器替换或结构补丁。

以下 `DLT2` 是早期 section 设计，不是当前独立 Patch 的字节布局：

> **为什么不用预序 `EntryId` 定位**：预序 ID 在文档头部插入一条语句就会整体平移 +1，
> 不能直接作为跨版本增量目标。`DELT` 必须使用**稳定逻辑路径**（`scope + ident (+ #ord)` 或匿名位置索引）定位目标。

```text
DELT:
0  4  magic = "DLT2"
4  8  base_model_hash   // 校验基础模型（u64）
12 4  op_count
...   ops[]
```

每条 `op`（16 字节，载荷存于本文件的 `ENTR`/`VALU`/`TAIL`/`MOUN` 片段或 `STRT`）：

```text
0  1  op        1=replace_entry 2=insert_entry 3=delete_entry
                4=move_entry    5=set_tail     6=set_mounts
1  1  flags     bit0 has_new_payload
2  2  reserved
4  4  target    StringId（规范化结构路径，如 /Panel/Title 或 /List/#2）
8  4  a         新 EntryId / TailId / mounts CHLD offset（按 op）
12 4  b         插入位置索引 / mount_count / move 目标父路径 StringId
```

- 所有操作均只针对 L0 固定结构（Entry / Tail / Mounts / Container 成员），**不引入 Profile 字段号**。
- `/List/#2` 是规范化结构地址；源码引用中的 `List.#2`（或 `/List.#2`）在普通树内导航时解析到同一列表位置，但不改变 Wire 地址统一使用 `/` 的约定。
- 应用语义：`apply(base, delta)` 必须满足 `model_equal(apply(A, diff(A, B)), B)`。
- 设计约束：delta 只表达 L0 模型级变更，不表达文本空白/注释变更；文本层的增量编辑由 L1-Text 的行级重扫处理。

### 8.3 无冗余共享结构值差量（`DLT3` / `ValueDelta`）

当收发双方已经持有**完全一致的结构骨架**（由 `hash_structure(m)` 校验：相同的 package / usings / mounts / entry 名字 / typeargs / params / 容器形态 / tail 种类 / 声明类型），仅叶子值（标量、`null`、`Ref`、`${Eval}`）发生变化时，每个叶子值在规范预序遍历下都有确定且稳定的序号 `slot_id = 0..N-1`。此时可使用无冗余的 `DLT3` 编码：

```text
DLT3:
0   4   magic = "DLT3"
4   1   flags           // bit0=has_base_hash, bit1=has_target_hash, bit2=has_container_ops
5   8   struct_hash     // u64: hash_structure(base)，应用时强校验
[+8]    base_hash       // 仅当 bit0=1
[+8]    target_hash     // 仅当 bit1=1
...     uleb128 change_count
...     changes[]:
          uleb128 slot_delta   // 相对上一 slot_id 的增量（升序）
          u8      val_tag      // 0=Null, 1=BoolFalse, 2=BoolTrue, 3=Int(zigzag uleb128),
                               // 4=Float(8B IEEE754), 5=String(len+utf8), 6=NaN, 7=Inf,
                               // 8=NegInf, 9=Ref(结构化 part), 10=Eval(结构化 part),
                               // 11=RunBool(len + bit-packed), 12=RunInt(len + zigzag[]),
                               // 13=RunFloat(len + f64[])
          ...     value_payload
[if bit2=1]
...     uleb128 container_op_count
...     container_ops[]:
          uleb128 container_id // base 规范预序容器序号（零路径字符串）
          u8      kind         // 0=Truncate(new_count), 1=AppendBareLeaves(items[]),
                               // 2=ReplaceEntries(raw_arena)
```

- **零结构冗余**：不含任何路径字符串、字段名、类型名或外层 `payload_arena` 头；`include_hashes=false` 时包头仅 13 字节，连续同类嵌套字段/数组自动合并为 `RunBool`（1 bit/项）、`RunInt`、`RunFloat`。
- **嵌套结构体与嵌套容器**：支持任意深度嵌套结构体与多维列表；通过 `try_diff_compact(A, B)` 还可对嵌套容器的截断（`Truncate`）、尾插标量（`AppendBareLeaves`）与替换（`ReplaceEntries`）按 `container_id` 无路径编码。
- **安全回退**：根帧或顶层结构不一致时返回 `std::nullopt`，调用方可回退到通用结构差量（见 §8.2）。
- **可逆性**：`invert_value_delta(base, delta)` 支持 O(changed) 生成精确逆差量用于 Undo。

---

## 9. 确定性

同一模型 → 同一字节序列，必须满足：

1. 实体 ID 按预序分配；同一输入文本的 parser 必须稳定。
2. 字符串表按字节序排序；不依赖哈希遍历序。
3. 所有 padding 为零。
4. 浮点用 IEEE754 bit 模式，不用十进制字符串。
5. 可选 section 的顺序固定：`STRT, REFS, TYPE, VALU, TAIL, MOUN, CONT, ENTR, CHLD, ROOT, META, HASH, SPAN, SRCE, FNAM, INDX, PROF, DELT`。
6. `model_hash` 用固定种子、固定字段顺序计算；不包含 span/source（否则同一结构不同文件哈希不同）。
7. 编码器可以省略可选 section；`wire` 与 `full` 是不同 profile，不要求同字节。

节点预算是读取策略，不写入文件。`wire::decode` 按 `ValidateLimits` 默认检查至多 400 万个节点。读取大型离线文档时，可用 `DecodeOptions::max_nodes` 显式选择预算；命令行加载模型使用 `ValidateLimits::offline_max_nodes`（800 万）。改变节点预算不会跳过索引、循环或深度检查。

---

## 10. 性能预算（v0 目标，C++/Rust 实现）

| 操作 | 目标 | 说明 |
|---|---|---|
| 打开（mmap） | O(1) | 只读 header + section 表 |
| 随机取 Entry | O(1) | 数组下标 |
| 取名字/字符串 | O(1) | STRT 切片，无复制 |
| 遍历一个容器 | O(k) | CHLD 连续数组 |
| 全量解码为只读视图 | ≥ 500 MB/s | 不建树、不复制字符串 |
| 全量解码为可变模型 | ≥ 100 MB/s | 一次性分配 arena |
| 文本 parse | ≥ 50 MB/s | 单遍、无回溯 |
| 文本 print | ≥ 100 MB/s | 规范形 |
| 内存放大 | ≤ 1.5× 源文本 | full profile；wire 更小 |
| 增量应用 | O(changed) | 不改整树 |

这些是**设计预算**，不是当前原型（Python）的指标。原型只验证格式可往返、可确定。

---

## 11. 与文本的关系

```text
            ┌──────────────┐
  .vsl ────▶│  Lexer/Parser│──┐
            └──────────────┘  │
                              ▼
                        ┌──────────┐
                        │  Model   │  Entry / Container / Mount / Tail / Type / Value
                        └──────────┘
                              ▲
            ┌──────────────┐  │
  .vslb ───▶│ VSLB Decoder │──┘
            └──────────────┘
```

- 模型是唯一真相；文本和 VSLB 都是编码。
- 文本 parser 直接产出 arena 形状（或可线性转换为 arena），不建中间 AST 再转。
- VSLB decoder 产出同一 arena 的只读视图；需要修改时再 copy-on-write。
- printer 从模型打印；不关心模型来自文本还是 VSLB。
- 文本→VSLB→文本 必须模型相等；VSLB→文本→VSLB 必须字节相等（同 profile、同确定性规则）。

---

## 12. 非目标

- 不做"压缩格式"（LZ4/zstd 是外层容器的事；VSLB 只做结构紧凑）。
- 不做"跨版本自动迁移"（version 不同直接拒绝；迁移工具另做）。
- 不做"把 Profile 语义编进二进制"（Profile 是外部引用；VSLB 只存模型）。
- 不做"文本与二进制逐字节对应"（二进制是模型编码，不是 token 流）。
- v0 不做 delta 实现（只留格式）。

---

## 13. 待定

1. `INDX` 的地址规范化是否包含 `package` 与 `using` 解析结果（当前：包含 `package`，不含跨文件解析）。
2. `model_hash` 是否包含 Profile 版本（当前：不包含；缓存键应把 Profile 哈希拼在外面）。
3. `HASH` 是否同时支持按需延迟计算 vs 编码期必写（当前：可选 section，大文档推荐编码期写入）。
4. 是否需要"列式表" section 优化大表格（当前：CHLD + Entry 数组足够；列式留作 v1）。
5. 是否需要 `SRCE` 分片/压缩（当前：原始 UTF-8；外层可压缩）。
