# 04 · 设计决策记录

> 历史记录中的旧挂载写法不再接受。当前语法、作用域与迁移规则见[分组元信息与独立声明](metadata.md)。

> 格式：每条决策记录**背景 / 裁决 / 后果**。
> 编号规则：新增决策前先 grep 全文，取 `VSL-D` 最大号 +1。已撤销的决策保留，不重编号。
> 决策是对"为什么这样设计"的冻结；实现可以变，理由不能丢。

---

## VSL-D001 · verySL 是结构层，不承载任何域语义

**背景**：若核心直接处理 UE 类型，每次扩展资产类型都需要修改语言实现。
**裁决**：verySL 只定义结构（词法/语句/块/值/地址/规范化）。类型、字段、域、规则、展开、后端
全部由 Profile / Host 提供，且 Profile 用 verySL 自己书写。
**后果**：
- 语言层可以独立测试、独立发布、独立演进。
- 没有 Profile 时，verySL 仍可作为"结构化文档解析器"使用（C0/C1）。
- "这个功能该不该进核心"有了判定树（见 02-architecture §9）。

---

## VSL-D002 · 只有两个原语：声明与关系

**背景**：声明的形态很多（节点、属性、连接、函数、事件、注解、锚点……），但它们都能归约为
"把一个名字绑定到结构"和"把两个端点连起来"。
**裁决**：verySL 的语义本体只有两个原语：
- **声明**：`Name : Type = Value` / `Name : Type { ... }` / `Name = Value`；
- **关系**：`A <- B` / `A -> B` / `A <-> B`。

`=>` 是"有序声明"，`[]` 是"有序容器"，`@` 是"挂载"，`.`/`/` 是"地址"——都是这两个原语的投影，
不是第三、第四种原语。
**后果**：
- 新语法提案必须能归约为二者之一；归约不了就是可疑的。
- 图模型天然是"节点 + 边"，不需要另造一套执行图。

---

## VSL-D003 · 正文零关键字；文件头只有两个位置约定

**背景**：正文零关键字可行且必要，但 `package` / `using` 无法完全避免。
**裁决**：
- 正文（块内、值内）**没有**关键字。`package` / `using` / `Type` / `Rule` 在正文里都是普通名字。
- 文件头允许两个**帧指令**：`package <path>` / `using <path>`，仅在"文件开头 + 整行 + 路径"这一
  位置被识别。它们是位置约定，不是关键字。
**后果**：
- `package : Module = { ... }` 在正文里是合法声明。
- 帧区结束后再出现 `package /X`，是两条语句，语义层报 W1003。
- 不允许通过"再加一个关键字"来扩展语法。

---

## VSL-D004 · 一套文法，多种域；域差异是语义白名单

**背景**：为不同块各写一套文法，最终会长出第二份递归实现。
**裁决**：parser 只有一套 `statement` 文法，接受全部连接词。块属于哪个域、域允许哪些连接词，
由 L4 按 Profile 检查。核心预置五个域（object / call / flow / attribute / schema）。
**后果**：
- parser 不得 import Profile，不得按域分叉。
- 非法组合是**语义错误**（E0303），不是语法错误。
- 新增域 = 新增 Profile 数据，不改 parser。

---

## VSL-D005 · parser 零语义

**背景**：在解析阶段将 `.X` 折叠成枚举值会限制名称解析。
**裁决**：parser 只产出结构。不做名字解析、不做类型判断、不判断 `.X` 是成员还是枚举、
不判断 `Name {}` 是节点还是结构体、不读 Profile。
**后果**：
- 所有歧义在 L2–L4 用声明类型回答。
- parser 可以在没有 Profile 的情况下独立测试（C0）。
- 错误分层清晰：语法错误在 L1，解析错误在 L2，类型错误在 L4。

---

> **v0.2 更新**：删除匿名袋 `@{...}`。v0.2 的挂载必须具名（`@name`），因为
> Profile 需要按名字校验、wire 需要结构化的 `mount.path`。`@{}` 不是合法挂载。

## VSL-D006 · 只有一种 `@`，袋名承担分类

**背景**：用前缀同时表示来源和可丢弃性，会增加语法分支。
**裁决**：verySL 只有一种挂载符 `@`：
- `@name` 裸装饰；
- `@name{...}` 具名袋；
- `@!id` 锚点引用；
- `@id = ...` 锚点定义。

分类由袋的名字承担（`@meta{}` / `@layout{}` / `@annotation{}`），不靠符号前缀。
**后果**：
- parser 只有一条挂载产生式。
- 新增分类 = 新增袋名，不需要新符号。

---

## VSL-D007 · 数字规范形是十进制最短往返

**背景**：数字的拼写必须由值唯一决定，否则 printer 会在 `0xFF` / `255` / `0xff` 之间摇摆。
**裁决**：
- 整数一律十进制；`0x` 是输入糖，模型存整数，打印十进制。
- 浮点用最短可往返表示；不输出无意义尾零；`-0` 归一为 `0`。
- 非有限值固定 `nan` / `inf` / `-inf`。
**后果**：
- 数字是值，不是词素；模型不保存原始拼写。

---

> **已被 VSL-D023 / D029 取代（v0.2）**：v0.2 不再有独立的 App 模型；应用值是 Entry 的投影，
> 容器是一个 `Container`，role 由位置决定。以下保留为历史记录。

## VSL-D008 · 应用值的载荷是值；应用语句的载荷是块

**背景**：`Name { ... }` 在语句位置是"调用/实例化"，在值位置是"构造/记录"。如果两者共用一个
"块"节点，模型就无法区分"成员连接"和"字段值"。
**裁决**：
- **语句位置**：`Name { statements }` = 应用语句，载荷是 `Block`。
- **值位置**：`Name { entries }` = 应用值，载荷是 `ObjectValue`（条目是值/字段）。
- `[]` 不分位置：它永远是 `ListValue`（有序条目表）。`Name[...]` 在语句位置是应用语句、
  在值位置是应用值，载荷节点相同；语句位置额外允许列表条目带块（`Child : T { … }`）。
**后果**：
- 模型类型清晰：`Block` 只含语句，`ObjectValue` 只含值。
- 同一段文本在不同位置解析成不同模型，这是**位置决定角色**的直接体现。
- printer 对两者的输出形态相同，但节点类型不同。

---

## VSL-D009 · 表格形态必须写 `=`

**背景**：表格形 `Name : [T{f1,f2}][N] [ {...}, ... ]` 省略 `=`，靠"类型后直接跟序列"
的并置来省字符。它有效，但引入了一条并置特例。
**裁决**：verySL 的表格必须写 `=`：
```vsl
Scores : [Row{Name, Score}][3] = [
    { "Ada", 100 }
]
```
**后果**：
- 文法少一条并置特例；`:` 后只能是类型 + （值 | 体 | 块）。
- 如果未来证明并置值得，作为**主版本**变更再加，不在 v0 偷偷加。

---

## VSL-D010 · v0 没有表达式；运算符保留但不可用

**背景**：算术和比较表达式可由规则展开成 pure 节点。verySL 的定位是结构层，
计算是 Host 的事。
**裁决**：
- v0 没有中缀表达式、没有运算符优先级、没有函数求值。
- 运算写成命名应用：`Add { A <- x, B <- y }`。
- `+ - * % & | ^ ~ ? $` 被词法器识别为 `RESERVED`，出现即 E0006，并给出"写成应用"的提示。
**后果**：
- 语法可判定性极强；不需要表达式 parser。
- 需要表达式的 Profile 必须在自己的层加子文法（作为扩展，不修改 verySL 核心）。

---

## VSL-D011 · 物理嵌套就是作用域

**背景**：块嵌套天然提供词法作用域。
**裁决**：verySL 不提供任何显式 scope 语法。块即作用域；子块可见父块；跨域用 `/` 绝对路径
或 `using`。同层重名用 `#ord` 消歧。
**后果**：
- 语法更小，投影更直接。
- 长路径只出现在"该嵌套却没嵌套"的模型里，那是 Host 的投影问题，不是语言问题。

---

> **v0.2 更新**：分隔符与挂载位置由 VSL-D024/D025/D030 进一步统一；"规范形是模型的纯函数"
> 与"v0 不保留注释"不变。

## VSL-D012 · 规范形是模型的纯函数；v0 不保留注释

**背景**：printer 的择形若依赖输入文本，reprint 永远不收敛。
**裁决**：
- printer 只依赖模型；格式化不是风格选项。
- 注释是 trivia，不进入模型，规范形不输出注释。
- 规范形的空格、缩进、换行、尾逗号规则全部写死在 §12。
**后果**：
- C1 必须通过定点测试。
- 注释保留留给 formatter 的独立策略（未来），不影响 parser/printer 的定点。

---

> **v0.2 更新**：`;` 仍是换行别名；换行/逗号的统一由 VSL-D030 定义。

## VSL-D013 · `->` 的目标与载荷至少一个

**背景**：`-> { ... }` 是回调块，`-> Target` 是跳转；两种形态都很常用。
**裁决**：`->` 的右侧是 `[target] [block]`，两者至少出现一个；都没有是 E0116（已从与 `...P` 冲突的 E0115 拆分）。
**后果**：
- `Name -> { ... }`（匿名回调）和 `Name -> Target`（命名跳转）都合法。
- 无头 `-> { ... }` 也合法（跳进匿名体）。
- 模型 `OutTail` 的 `target` 可为空，`block` 可为空，但不同时为空。

---

## VSL-D014 · `Name()` 与 `Name` 是不同模型

**背景**：需要区分 `X : T` 与 `X : T()`；空参数组携带"这是一次调用/签名"的信息。
**裁决**：verySL 模型记录 `has_paren`；`Name()` 与 `Name` 不相等。printer 必须保留空括号。
**后果**：
- 不会把 `F()` 打印成 `F`。
- 语义层可以据此判断"用户显式写了调用"。

---

> **已被 VSL-D027 取代（v0.2）**：类型参数允许出现在任何 head 后，由域决定是否合法。

## VSL-D015 · 类型参数只出现在类型位置

**背景**：`Name<T>(x)` 这种"头 + 类型参数"会与 `<` 比较、与路径解析纠缠。
**裁决**：`<...>` 只出现在类型位置（`:` 后、值位置的应用、序列元素类型）。语句头不允许类型参数。
节点级泛型由 Profile 用字段表达，不进入 verySL 的核心语法。
**后果**：
- `<` 永远没有"比较"歧义（v0 也没有比较）。
- `Map<K, V>` 的逗号是强制的（E0113）。

---

> **v0.2 更新**：`@out` 拼写不变；挂载位置统一 trailing（VSL-D025），不再有类型之后的位置。

## VSL-D016 · 锚点按源序合并；同字段冲突是错误

**背景**：按源序合并锚点和补充定义时，需要避免"同字段覆盖"的隐式优先级。
**裁决**：
- 同一 `id` 可多次定义，按源序合并：列表拼接、字段并集。
- 同字段在两次定义中给出不同的标量值 → E0204。
- 明确**不做** mixin / override 的多基底合成。
**后果**：
- 合并是确定的、可审计的。
- 需要"覆盖"时，写一个新字段值或新锚点，不引入优先级表。

---

## VSL-D017 · 字符串的规范表示

**背景**：字符串需要在围栏和双引号之间确定唯一的规范表示。
**裁决**：完整继承：
- 含换行 → 围栏（`"""` / `'''`，按最少围栏增长择味）；
- 不含换行 → 引号包裹（按更少转义择味）；
- 包裹形不入模型，printer 按值重推；
- 围栏边距 = 闭合围栏缩进，剥离后存储。
**后果**：
- 字符串的定点免费获得。

---

## VSL-D018 · 删除读路径必须同时给具名诊断

**背景**：删掉 `T(out)` 的读路径却不给诊断，旧写法会静默变成 `in`，
引脚方向悄悄反转。
**裁决**：任何"以前能读、现在不读"的形态，**必须**在删除的同时产出带名字的诊断，
且诊断必须说明替代写法。
**后果**：
- verySL 的废弃策略是"具名拒绝"，不是"静默忽略"。
- 对 v0 而言，所有未定义的写法（`let`、`T(out)`、`@@!N` 等）都应报 E0102 并给出替代。

---

## VSL-D019 · 一致性等级必须可测

**背景**：实现进度与文档清单容易脱节。
**裁决**：实现必须声明 C0 / C1 / C1W / C2–C5 中的一级，并且该等级有对应测试。等级不可自封。
**后果**：
- 先做 C0/C1 就能交付一个有用的结构化解析器。
- 不允许"实现了 C4 但 C1 定点不过"的等级声明。

---

## VSL-D020 · v0 没有兼容层

**背景**：保留废弃语法会增加解析器的维护成本。
**裁决**：v0 只接受本规范定义的形态。未定义的写法（`let`、`T(out)`、`@@!N`、`@?N`、`@~N`、
`meta {}`、`@ (x,y)`、`returns {}`、`package Foo.Bar`、`out A : T`、`T&`、`reference = true`、
`(advanced)` 等）**一律**报错，不做兼容读。
**后果**：
- 语言干净，parser 可判定。
- 迁移工具（如果有）在 verySL 之外做文本转换，不污染核心。

---

## VSL-D021 · 帧指令是"位置约定"，不是关键字

**背景**：VSL-D003 需要 `package` / `using`，但又要保持"正文零关键字"。
**裁决**：帧指令只在文件头、且整行形如 `词 + 路径` 时识别。识别是两 token 前瞻，不建立关键字表。
**后果**：
- 同一个词在正文里可以自由用作名字。
- 帧区规则是文档级的，不影响块内文法。

---

## VSL-D022 · 只保留五域，域可扩展但不得改 parser

**背景**：域太多会退化成"每个域一套文法"。
**裁决**：核心只预置 `object` / `call` / `flow` / `attribute` / `schema` 五域。Profile 可以定义
新域名，但新域只能引用既有连接词集合，不能新增连接词或括号。
**后果**：
- 连接词与括号是封闭的五元表，域只是白名单的组合。
- 新增语法 = 新主版本，不是新域。

---

## 待定

以下问题尚未拍板：

- 注释是否进入模型（当前：否）。
- `Mention` 是否默认警告。
- `using` 是否支持别名 / 相对路径 / glob。
- `-> [A, B]` 是否作为规范形，还是多条语句的糖。
- 多返回值语法。
- 模型序列化格式。


---

## VSL-D023 · 一个 Entry：所有成员/语句/参数/列表项共用一套文法（2026-12-08，v0.2）

**背景**：v0.1 有 `statement`、`entry`、`paren-entry`、`anno-entry` 四套产生式，表达的是同一件事：
一个有可选名字、类型、值/块的成员。parser 因此有三条成员解析路径，任何新形态要改三处。

**裁决**：

- 全语言只有一个 `Entry`：
  ```text
  Entry { head?, typeargs, params?, tail?, mounts[], span }
  ```
- 两种形态：
  - `node-entry = [head] [params] [tail] {mount}`（有主体，挂载 trailing）；
  - `metadata-entry = mount {mount}`（无主体，挂载 leading）。
- 顶层语句、块成员、列表项、参数、bag 项、对象字段都是 `Entry`。
- `paren-entry` / `anno-entry` 删除。

**后果**：

- parser 只有一条成员解析路径；域差异只在 L4 白名单。
- 参数/字段/列表项的模型同构，Profile 可以统一描述。
- 二进制只需一套 Entry 记录。

---

## VSL-D024 · 一个 Container：三种括号 + 位置角色 + 统一分隔符（2026-12-08，v0.2）

**背景**：v0.1 模型有 `Block` / `ObjectValue` / `ListValue` / `ParenGroup` 四个类，成员都是 entry；
差别只有括号种类与角色。分隔符规则也分四套（块换行、列表/参数/bag 逗号）。

**裁决**：

- 一个 `Container { kind, role, entries[] }`：
  - `kind` = brace / bracket / paren；
  - `role` = block / object / list / params / bag，由位置决定。
- 条目之间用 `,` 或 `NEWLINE`，可尾随；规范形单行用 `,`、多行用换行。
- 不再有"方括号内换行无效"的特例。

**后果**：

- 模型少三个类；printer 只按 kind/role 选择括号。
- 同一段 `{ ... }` 在值位置是 object、在语句位置是 block、在 mount 位置是 bag；
  parser 不看内容，只按调用点决定 role。
- 二进制只需一套 Container 记录。

---

> **v0.3 修订**：D032/D033 取消 bag 邻接，允许 leading（裸）与 trailing（可载荷）；
> `@a{...}` 改为 `@a = {...}`。以下保留为 v0.2 历史。

## VSL-D025 · 挂载统一 trailing；metadata-entry leading；bag 必须邻接（2026-12-08，v0.2）

**背景**：v0.1 的 `@` 有四个位置（头后、类型后、装饰行、锚定义），且 `X @a { ... }` 有歧义：
`{ ... }` 可能被 `@a` 吃掉当 bag，也可能属于 X 的 body。

**裁决**：

- node-entry 的挂载**永远 trailing**：`X : T = 1 @doc{...}`、`X { ... } @a`、`A : T @out`。
- metadata-entry 的挂载**leading**：`@doc{...}`、`@theme = @meta{...}`、`@!base`。
- 只有一个 mount 文法：`@` + (`!`?) path + (bag | `=` value/mount)。
- **bag 的 `{` 必须紧贴路径**：`@a{...}`。带空格的 `@a { ... }` 中 `{` 属于宿主 entry；
  在 node-entry 里是 E0123（顺序错误），在 metadata-entry 里是 E0124。

**后果**：

- `X @a { ... }` 不再歧义：它被诊断为"挂载在 tail 之前"，恢复为 `X { ... } @a`。
- printer 只有一个挂载位置，不再需要在四个位置间选择。
- `@out` 仍是唯一拼法，但位置在 tail 之后。

---

> **v0.3 修订**：D034 禁止 bag 内二级 meta，层级改由 bag 成员数据承担；D036 用 `Meta` 分类扩展。
> 以下保留为 v0.2 历史。

## VSL-D026 · 元信息层级 = 结构嵌套（规范形）+ 路径寻址（简写）（2026-12-08，v0.2）

**背景**：v0.1 的 bag 只能放 `name = value`，无法表达"元信息上的元信息"。

**裁决**：

- bag 是 `Container`，内容是 `Entry`；因此 bag 里可以放 `metadata-entry`，层级免费。
- 支持两种等价写法：
  1. 结构嵌套（规范形）：`@doc{ text = "HP" @i18n{ lang = "zh" } }`；
  2. 路径寻址（简写）：`@doc.text = "HP" @doc.i18n.lang = "zh"`。
- parser **保留**路径形态；归一化为嵌套树是 L2 的可选能力，不在 C0/C1 强制。
- 合并规则：bag 并集、标量冲突、列表拼接、裸标记 + 载荷 = 载荷。

**后果**：

- 元信息层级没有深度限制。
- 成员、成员之成员、元信息、元信息之元信息共用同一套 `Entry`/`Container`/`Mount`。
- 二进制的 mount path 是结构化 `Ref`，不是拼接字符串。

---

## VSL-D027 · 类型参数允许出现在任何 head 后（2026-12-08，v0.2）

**背景**：v0.1（D015）把 `<...>` 限制在类型位置，避免与比较/路径纠缠。v0.2 已无比较运算，
且统一 Entry 后，`F<T> { ... }` 是自然的应用写法。

**裁决**：

- `head = ref [ "<" type-arg { "," type-arg } ">" ]`。
- 语句头、值应用、参数都可以带类型参数；是否合法由域/Profile 决定。
- 类型参数只接受类型，不接受 `K: V` 约束（E0113）。

**后果**：

- `F<T> { ... }`、`Map<K, V>`、`Result<T>` 同一套写法。
- 域层可以拒绝 `A<T> : T` 这类 statement-position 用法，但 parser 不做特判。

---

## VSL-D028 · VSLB 是 L0B 一等编码，不是缓存（2026-12-08，v0.2）

**背景**：v0.1 把文本当唯一入口，模型是内存树；大文档加载、随机访问、增量编辑都要另建索引。

**裁决**：

- 文本（L0T）和二进制（L0B）是同一 L1 模型的两个 front door。
- VSLB：平坦 arena + u32 ID + 字符串表 + CHLD 数组 + 可选 span/source/index/delta。
- 确定性：同一模型 → 同一字节；实体 ID 预序；字符串表排序；固定 section 序。
- 两种 profile：`full`（span/source）/ `wire`（紧凑）。
- 一致性等级新增 **C1W**：C1 + 编解码 + 确定性 + 文本↔二进制模型相等。
- 详细布局见 [wire-format.md](wire-format.md)。

**后果**：

- 语法特性必须能映射到平坦 arena；映射不了就不进 v0.2。
- 文本 parser 直接产出可编码的模型，不建中间 AST 再转。
- 零拷贝/索引/delta 是实现目标，不是 v0.2 parser 的前提。

---

## VSL-D029 · 值是 Entry 的投影（2026-12-08，v0.2）

**背景**：v0.1 有独立的 `App` 结构（head + typeargs + payload），与语句的 `head + tail` 重复。

**裁决**：

- 值 = 标量 / 引用 / 容器 / mount / **EntryValue**。
- 应用值 `F { ... }` / `F[...]` / `F(...)` 是一个 `Entry`（head + tail/params），外面套 `EntryValue`。
- 文本 parser 在值位置构造 `Entry`；VSLB 用 `Value.kind=entry` 指向 Entry 记录。

**后果**：

- 二进制只有一种 Entry 记录，没有 App 第二套。
- 值/语句的差别只在位置和域，不在模型形状。

---

## VSL-D030 · NEWLINE 是通用分隔符，`, ` 等价（2026-12-08，v0.2）

**背景**：v0.1 用括号深度决定换行是否有效：`{}` 内有效、`[]`/`()` 内无效。这导致
"块用换行、列表用逗号、参数用逗号、bag 用逗号"四套规则，且 `[` 里不能换行分隔。

**裁决**：

- NEWLINE 是通用分隔符；`,` 与它等价；可尾随；`;` 是别名。
- 换行只在两处抑制：
  1. `<...>` 内；
  2. 紧跟续行 token（`:` `=` `<-` `->` `<->` `=>` `,` `@` `.` `/`）时。
- 不再有括号深度特例。

**后果**：

- 块、列表、参数、bag 共用一条 `sep` 规则。
- `[1
2]`、`{ x = 1
 y = 2 }`、`(A
B)` 都合法。
- 规范形单行用 `, `，多行用换行且不输出逗号。

---

## VSL-D031 · 一个 mount 一个载荷；metadata-entry 没有 entry 级 `=`（2026-12-08，v0.2）

**背景**：v0.1 的 `@a = v` 与 `@a{...}` 是两种挂载形态；`metadata-entry` 又允许一个
entry 级 `=`，导致"这个 `=` 属于 entry 还是 mount"的歧义。

**裁决**：

- mount 自带载荷：`@a{...}`（bag）、`@a = v`（值）、`@a = @b{...}`（mount 值）。
- metadata-entry = `mount { mount }`，没有 entry 级 `=`。
- `@a{...} = 1` 是 E0117（mount 已有载荷）。
- `@a @b = 1` 是 a 裸标记 + b 的值为 1（合法）。

**后果**：

- "一个挂载一个载荷"是硬规则，二进制 payload_kind 单值。
- 挂载的归属由 entry 位置决定，不再猜 `=` 的归属。


---

## VSL-D032 · mount 的 bag 一律用 `=`，取消 `@a{...}`（2026-12-08，v0.3）

**背景**：v0.2 允许 `@a{...}` 作为 bag，为了和宿主 body 的 `{...}` 区分，引入了"bag 括号必须
紧贴路径"的邻接规则，并配 E0123/E0124。用户认为这条歧义判断别扭。

**裁决**：

- mount 的载荷**只有一种连接词**：`@a = value`。
- bag 写成 `@a = { ... }`；`@a{...}` 不是 bag（E0127）。
- 删除邻接规则、E0123、E0124。

**后果**：

- `X @a { ... }` 不再有歧义：`@a` 是裸挂载，`{...}` 是 X 的 body；canonical `X { ... } @a`。
- `@a{...}` 迁移为 `@a = {...}`；formatter 自动改写。
- mount 文法只剩一个连接词，wire 的 payload_kind 更明确。

---

## VSL-D033 · leading 挂载是裸标记，trailing 挂载可带载荷（2026-12-08，v0.3）

**背景**：v0.2 要求挂载必须 trailing，`X @a : T` 报 E0123。用户希望挂载位置更自然。

**裁决**：

- node-entry 的挂载可以出现在 tail 之前（leading）或之后（trailing）。
- **leading 挂载不允许载荷**：它后面的 `=` 属于 entry 的 tail。
  `X @a = 1` = X 的值 1 + 挂载 a（裸）。
- **trailing 挂载允许载荷**：`X = 1 @a = 2` = X=1 + a=2；`X : T @a = {...}`。
- metadata-entry 的挂载是 leading，可带载荷。
- canonical 一律 trailing；printer 把 leading 移到 trailing。

**后果**：

- 删除 E0123；`X @a { ... }` / `X @a : T` 自然解析并归一。
- `X @a = 1` 与 `X = 1 @a = 2` 语义不同，但规则简单：载荷属于 trailing 的主体。
- 用户可以用最自然的位置写挂载，formatter 统一。

---

## VSL-D034 · meta 内部不再有二级 meta；bag 是成员表（2026-12-08，v0.3）

**背景**：v0.2 允许 bag 里放 metadata-entry，实现"元信息上的元信息"。用户要求一旦进入 meta
内部，就不再支持二级 meta，靠成员来支持。

**裁决**：

- bag 是**成员表**：条目必须具名；只能是 flag / `name = value` / `name : Type`。
- bag 内**不能**出现 `@`（E0125），成员也不能带 `@` 挂载（E0125）。
- 元信息内部没有二级元信息；层级由 bag 的**成员数据**承担：
  `@doc = { i18n = { lang = "zh" } }`（i18n 是数据成员）。
- 需要更多元信息？挂成外层成员的同级成员：`X ... @doc = {...} @range = {...}`。

**后果**：

- 元信息是扁平分类实例；每个分类实例是一张成员表。
- 删除 E0126 的旧语义，新增 E0125/E0126 作为 bag 结构检查。
- 序列化更简单：bag 是 Container，不会递归 mount 树。
- 分类的字段类型可以是结构体（`I18n : Type`），层级由数据完成。

---

## VSL-D035 · `@!` 支持引用 + 差量（2026-12-08，v0.3）

**背景**：v0.2 的 `@!` 只是裸引用，不能带载荷；用户要求"@! 的方式也考虑支持"。

**裁决**：

- `@!a` = 纯引用。
- `@!a = v` / `@!a = { ... }` = 引用 + 差量（base + delta）。
- delta bag 是成员表（不得含 `@`）；合并规则见 §8.5。
- 删除 E0118；引用环 E0307（L2 检测）。

**后果**：

- 元信息可以复用：`Title ... @!theme = { color = "red" }`。
- 引用与定义复用同一个 `Mount`：`ref` 标志 + payload。
- 序列化：flags + payload_kind 已足够，无需新 section。

---

## VSL-D036 · 元信息分类可由 Profile 扩展（2026-12-08，v0.3）

**背景**：用户希望"meta 可以扩展分类来支持后续的扩展"。

**裁决**：

- 元信息分类用 Profile 的 `Meta` 声明：
  ```vsl
  doc : Meta {
      target = [member, type, value]
      fields = [ { name = "text", type = Text } ]
      extends = [base]
      open = false
      merge = deep
  }
  ```
- 新分类 = 新 `Meta`；扩展分类 = `extends`，或在同名 `Meta` 上追加字段（由 L3 版本化合并）。
- 分类名是**单段标识符**；命名空间用引号名（`` @`ui.layout` ``），由 Profile 注册。
- 字段类型可以是结构体（`I18n : Type`），因此分类内部可以有数据层级，但仍没有 meta 层级。
- parser 只认识 `Mount`；分类语义、target、字段、合并策略全在 Profile。

**后果**：

- 新增/扩展元信息分类不改 parser，也不改 wire format。
- 分类名不再有 `.` 路径（D037），wire 的 Mount.name 是单个 StringId。
- `open` / `extends` / `merge` 是 L3 的语义；C0/C1 只保留名字与载荷。

---

## VSL-D037 · mount 名是单段分类名，wire 存 name + ordinal（2026-12-08，v0.3）

**背景**：v0.2 的 `@a.b.c` 路径与"禁止 meta 内二级 meta"冲突，也让 wire 需要 Ref。

**裁决**：

- mount 名 = `name [ "#" INT ]`，单段；不允许 `.` / `/`（E0128）。
- 需要命名空间时用反引号名（`` @`ui.layout` ``）或 Profile 注册别名。
- wire 的 Mount 记录存 `name StringId` + `ordinal`，不存 Ref。
- 层级由 bag 成员承担，不由 mount 名承担。

**后果**：

- `@doc.i18n.lang` 迁移为 `@doc = { i18n = { lang = "zh" } }`。
- Mount 记录更小、解码更直接；`#ord` 仍支持同名分类实例。
- 分类命名空间是 Profile 的事，不是语法路径。

---

## VSL-D038 · quoted ident 用反引号成对包裹（2026-12-08，v0.7 候选）

**裁决**：

- ident 可以是 bare 或 quoted；quoted 用反引号 `` `...` ``，不是双引号（双引号是 STRING）。
- 开闭成对；不能裸换行；空/未闭合 E0107；内部反引号用 `` `` `` 转义；无反斜杠转义。
- quoted ident 是一个**原子 segment**：内部 `.` `/` `#` `@` 空格都是字面字符；`#ord` 写在引号外。
- `quoted` 标记进入模型，printer 保留，避免 `A.B` 与 `` `A.B` `` 互改。

**后果**：路径/序号/装饰符只在引号外生效；quoted 可作 head、ref 段、字段名、类型名。

---

## VSL-D039 · meta 是 ident 上的 decorator；分类是普通 Type（2026-12-08，v0.7 候选）

**裁决**：

- 删除 `meta {}` 块、`Category` 关键字、`@a = {...}` 定义形。
- 分类就是普通 `Type`；四族是 `Meta` / `Supplement` / `Info` / `Annotation` 四个 Type。
- 命名实例是普通 typed entry：`theme : Theme { ... }`。
- decorator 只挂在 ident entry 上；payload 纯数据；meta 内没有 meta。
- 同一 ident 上同类型 decorator 按 Type 的 `merge` 合并；冲突 E0306。

---

## VSL-D040 · 分类前置，引用可前置/同线后置（2026-12-08，v0.7 候选）

**裁决**：

- 分类 decorator 只能前置；可跨行/空行/注释；绑定同层下一个 ident。
- `@!` 引用可前置，也可同线后置；后置必须紧跟 host 最后一个 token（有 body 时是 `}`），中间不能有 NEWLINE / `;`。
- 分类不能后置（E0135）；引用不能带 payload（E0131）。
- prefix/trailing 的 `,` 是 peer 分隔：逗号后必须是同类 decorator/ref；host 用空格/换行开始。
- `;` / NEWLINE 是 hard 边界：结束 trailing refs 与 entry。
- 多个 trailing refs 用逗号；逗号后不是 ref → E0136。

---

## VSL-D041 · 不用 `[[...]]` 作为 meta 分隔符（2026-12-08，v0.7 候选）

**背景**：曾考虑用双方法括号区分 meta bag。

**裁决**：不采用。理由：

- `[[...]]` 与 list-of-lists 的 `[[` 冲突；区分只能靠上下文/空格，空格敏感。
- `]]` 与嵌套 list 收尾混淆。
- 破坏“一个 Container、三种括号”的统一；VSLB 需要新 Container kind 或特判。
- 分类 decorator 已前置，`@Type{...}` 与 host `{...}` 由位置区分；`@` 已是标记。

**后果**：meta bag 保持 `{...}`；视觉区分靠 decorator 排版（一行一个、空行、`@` 高亮）。

---

## VSL-D042 · 逗号/分号层级（2026-12-08，v0.7 候选）

**裁决**：

- `,` 是当前上下文的 peer 分隔：prefix decorator、trailing refs、entry 序列各自成组。
- `;` 是 NEWLINE 的别名，hard 边界：结束 trailing refs / statement。
- 逗号后不是同类 peer，或 trailing comma → E0136。
- entry 序列中 `,` 是 soft run，`;`/换行是 statement 边界。

---

## VSL-D043 · 统一到对象模型（2026-12-08，v0.7 候选）

**裁决**：所有可描述的东西归纳为 **Object**：

```text
Object = ident + type? + members + meta + refs + scope
```

- 有 ident 的 Entry / frame 目标是 Object；没有 ident 的是 Value。
- Container 是 Object 的 body/成员序列，不是独立 Object。
- meta 只描述 Object，不描述 type/value/body/成员。
- 组合 = 同一 Object 多个 decorator；嵌套 = 成员 Object 的独立描述。
- No meta on meta：payload 是纯数据。
- 要描述匿名值/inline node/裸箭头：先命名成 Object。
- `@!ref` 是 Object 关联，不是复制/实例 delta；description Object 也是 Object。
- 对象模型是结构模型，不是 OOP；没有方法/运行时行为。

**后果**：decorator 语法不再按宿主种类扩展；任何新构造只要能命名，就自动可描述。


---

## VSL-D044 · 6 层严格单向架构：L0 Core Model 独立，Text/Wire 并列 L1（2026-12-08）

**背景**：原 10 层拆分（L0T/L0B/L1–L8）中，L0B（Wire）不得不向上依赖 L1 的模型类型，
原因是 L1 把"数据结构模型"和"文本编解码"揉在一起；同时 L2（Address/Scope）在 v0.7 对象模型下已非常薄。

**裁决**：收口为 **6 个严格单向依赖层（L0–L5）**：
- **L0 Core Model & Diff**：平坦 Arena 模型、Merkle 结构哈希、结构 Diff/Patch（唯一真相源）。
- **L1 Codecs**：L1-Text（`.vsl`）与 L1-Wire（`.vslb`）平级双通道，各自只依赖 L0。
- **L2 Profile**：自举元模型（Type / Field / Domain / Trait / Rule / Overlay）。
- **L3 Resolve & Graph**：作用域/路径解析 + 语义与域校验 + 中性关系图。
- **L4 Rule Pipeline**：R1–R4 图规约管线 + Provenance。
- **L5 Host & Tooling**：外部领域后端、资产适配、CLI/LSP。

**后果**：
- 消除所有向上依赖；L0 成为文本与二进制的单一模型真相源，避免两者版本漂移。
- 详见 [architecture.md](architecture.md)。

---

## VSL-D045 · 高性能结构 Diff 与增量是 L0 一等能力，路径定位且不依赖 Profile（2026-12-08）

**背景**：原设计中 diff 无明确归属层，且 VSLB 的 `DELT` 用预序 `EntryId` 定位目标、用 Profile 定义字段号。
预序下标在文档头部插入一条语句即全量平移失效，且让二进制层反向依赖 Profile。

**裁决**：
- Arena `u32` 下标仅用于存储/随机访问；Diff 与 `DELT` 必须使用**稳定结构路径**（`scope + ident (+ #ord)` 或匿名位置）定位目标。
- L0 内置不含 Span 的 64-bit **Merkle 子树哈希**（VSLB 可选 `HASH` section），diff 时同哈希子树 O(1) 剪枝，实现 O(changed) 结构对比。
- `DELT` 仅表达 L0 固定结构操作（`replace/insert/delete/move/set_tail/set_mounts`），不引入 Profile 字段号。

**后果**：
- 无需加载 Profile 即可对 `.vsl` / `.vslb` 做毫秒级结构 diff 与增量 patch（C1W 即可验收）。
- 消除 `L1-Wire → L2-Profile` 的反向依赖。

---

## VSL-D046 · 中性关系图（L3）先于规则引擎（L4 Graph → Graph 规约）（2026-12-08）

**背景**：原设计把 Rule Engine（L5）放在 Model/IR Graph（L6）之前，但
R2 Preview / R3 Expand 规则本身就需要查询图关系（上游连接、扇入扇出、相邻节点类型）。

**裁决**：
- L3 Resolve & Graph 在完成作用域、引用、类型与域检查后直接产出可查询的中性关系图（Node + Edge + Query）。
- L4 Rule Pipeline（R1 Normalize → R2 Preview → R3 Expand → R4 Lower）作为 `Graph → Graph` 的分阶段变换管线运行，每步派生强制记录 Provenance。

**后果**：
- 展开规则天然具备图查询能力，无需在规则引擎里重复建图。
- L5 Host 直接消费 L4 Lowered Graph，边界清晰。


---

## VSL-D047 · 统一寻址：`.` 系列与 `/` 系列分工，单树规范地址（2026-12-08，v0.7）

**背景**：原 v0.7 的 `ref` 禁止 `./A` 与 `../A`、`..` 仅限一层、禁止匿名/顺序节点寻址，
且 `.Member`（self）与 枚举值引用、L0 Diff 路径之间未统一。

**裁决**：建立统一树状寻址体系：
- `/` 系列面向命名空间与层级精确路径：
  - `/A/B`：根绝对路径；
  - `./A/B`：当前包/命名空间相对路径；
  - `../P`、`../../P`：精确逐层向上相对路径（支持多层 `../`）。
- `.` 系列面向对象/作用域成员：
  - `.Member`：当前作用域自身成员（self）；在枚举目标槽位下，L3 可按声明类型解析为上下文枚举值（parser 零语义）；
  - `..P`：智能向上查找——跳过当前 self（防同名遮蔽），沿父作用域链找最近的祖先成员 `P`；
  - 禁止 `...P`（E0115）。
- `Name#N` 与 `#N`（0 基）统一覆盖同名多实例与匿名节点，使文本引用、`@!`、L0 Diff/Patch `DELT` 和 VSLB `INDX` 共用同一套规范路径树。

**后果**：
- 消除 `...P` 丑语法，同时保留“精确退 N 层（`../../P`）”与“智能找外层（`..P`）”两种能力。
- 所有节点（含执行流匿名节点、列表项）皆可稳定寻址与 diff。

---

## VSL-D048 · 任意 Entry 均可前置挂 meta，覆盖执行流匿名 node 与值位内联调用（2026-12-08，v0.7）

**背景**：原 v0.7 限制只有带显式 `ident` 的 Object 才能带 meta，导致执行流中高频出现的匿名调用
（`PrintString { ... }`）、裸返回（`<- Temp`）和值位内联调用无法直接承载 `@Layout` / `@Guid` / `@Break` 等信息，
被迫膨胀为冗长的命名样板。

**裁决**：
- 宿主规则与 L0 模型 100% 对齐：**任何 Entry**（命名声明、执行流匿名调用、裸箭头 `<-`、值位内联调用 `EntryValue`、frame）均可带前置 decorator；纯标量/裸引用值不能带 meta（E0133）。
- 坚持**前置绑定**（如 `B <- @Layout{...} Clamp { ... }`），不采用易产生歧义的后置最近对象归属（`X <- Y {} @Doc{}` 仍为 E0135）。
- 取消前置区 inline 与 `@!` 的书写顺序报错（删除 E0134），由 printer 规范化排序。

**后果**：
- L0 模型零新增字段（直接复用 `Entry.mounts[]`）。
- 执行流保持简洁可读，同时完整支持 round-trip 元信息。


---

## VSL-D049 · 精确宽度基础标量与 `${ref}` / `"${ref}"` 求值引用（2026-12-08）

**背景**：跨领域数据表、引擎资产、协议配置需要精确宽度基础类型；同时需要区分"符号/图引用 `X`"与"配置/编译期值求值 `${X}`"，以及字符串插值 `"https://${Host}"`。

**裁决**：
- L2 `/vsl/meta` 内置 12 类精确宽度基础标量：
  `bool`、`byte`（`uint8` 别名）、`int8`、`int16`、`int32`、`int64`、`uint16`、`uint32`、`uint64`、`float`（f32）、`double`（f64）、`string`、`ref`。
- 值位支持 `${ref}`（L0 `ValueKind::Eval`，内嵌标准统一寻址 `ref`）；裸 `$` 仍报 `E0006`。
- 字符串字面量支持 `"prefix ${ref} suffix"` 模板插值（字面 `$` 用 `$$` 转义，通用覆盖引号与围栏字符串）。
- **严格分层**：L0/L1/VSLB/Diff 永远保形不求值；求值物化发生在 L3/L4（R1 Normalize / Eval），并强制附带 Provenance，未定义报 `E0201`，循环求值报 `E0307`。

**后果**：
- 文本定点律与落盘差量不被求值破坏。
- 配置域、资产与多后端类型映射获得原生基础标量与参数化能力。


---

## VSL-D050 · 字符串 `\x`/`\u`/`\U` 转义与有类型单码点隐式转换（2026-12-08）

**背景**：`""` 与 `''` 均作为字符串引号使用（VSL-D017），不宜再独占单引号给字符字面量；
但协议/配置/状态机同时需要“从数值写字符”和“从字符反推数值”。

**裁决**：
- **值 → 字符**：引号字符串支持 `\xXX`（2 位十六进制）、`\uXXXX`（4 位 Unicode 码点）、`\UXXXXXXXX`（8 位 Unicode 码点），非法码点或代理项报 `E0002`；控制字符在规范打印时输出 `\xXX` 保证定点往返。
- **字符 → 值**：不新增字符字面量前缀（保持词法极简）；在 L3 语义层，当目标槽位声明为整数标量（`byte` / `int8..64` / `uint8..64`）且值为单 Unicode 码点字符串（如 `Key : byte = "A"`、`Han : uint32 = "中"`）时，允许隐式转换为码点整数并做严格位宽范围校验。

**后果**：
- 零新增词法前缀，L0/L1/VSLB 保持原样并 100% 保形往返。
- 控制字节与任意 Unicode 码点均可无损书写与往返。

---

## VSL-D051 · Merkle 与 model_hash 统一升级为 XXH3-64（2026-12-09）

**裁决**：
- L0 的 `model_hash`、Entry/Container 子树哈希、VSLB `HASH` section 全部使用标准 **XXH3-64**，
  并做域分离（不同实体类型/字段前缀），避免跨类型碰撞。
- 不再使用实现私有的混合哈希；同一结构跨平台/跨构建得到同一 64-bit 值。

**后果**：缓存键、增量重算、Diff 剪枝、VSLB `HASH` 共用同一哈希；`tests/cpp/test_lsp_server` 覆盖 XXH3 稳定性。

---

## VSL-D052 · mmap、注释 Trivia、增量 Lexer 与 10k fuzz（2026-12-09）

**裁决**：
- `vsl::wire::MmapFile` 提供只读 mmap 打开 `.vslb`，直接交给 `VslbView`。
- L1-Text 保留注释 Trivia（`CommentTrivia`），不进入 L0 模型；formatter 可选择性回放。
- `IncrementalLexer` 保存行首 lexer 状态快照，编辑后从最早变动行重扫。
- `test_fuzz` 增加 10k 随机输入与 Trivia/IncrementalLexer 对拍。

---

## VSL-D053 · Workspace 增量依赖图与 early cutoff（2026-12-09）

**裁决**：
- L3 引入 `Workspace`：文档级依赖图（`using`/路径引用），记录 model hash 与 export signature。
- 文档更新时：
  - 相同 Merkle hash → 跳过 L3/L4（`skipped_unchanged_docs`）；
  - export signature 未变 → 依赖者不做级联失效（`early_cutoff_updates`）；
  - 需要时按需重算 dirty 依赖（`lazy_reanalyzed_dependents`）。
- `IncrementalStats` 暴露计数；`sync_dirty_documents()` 支持显式同步。

---

## VSL-D054 · 声明式 Rule DSL、fixpoint R3 与 E0402（2026-12-09）

**裁决**：
- Rule 模板支持点前缀占位符 `${.name}` / `${.type}` / `${.path}`，保持零关键字。
- R3_Expand 迭代到 fixpoint；派生节点带 Provenance；检测展开环 `E0402`。
- Profile 的 `Rule.emit` 可声明派生动作；C++ `IRulePass` 仅作为策略钩子。

---

## VSL-D055 · L5 Host SDK、扩展生命周期与 lowered IR（2026-12-09）

**裁决**：
- `ExtensionHost` 组合 Profile/Workspace/Validation/Rule/Backend；
- `IExtension` 支持 load/unload/replace（依赖检查 + 热替换）；
- `IBackendEmitter` 与声明式 `Binding` 结合，`emit_with_bindings` 优先走 `.vsl` 映射，fallback 才用 C++；
- `vsl lower` 导出 lowered IR；`test_host_c5` 覆盖 C5 端到端。

---

## VSL-D056 · LSP 3.17 JSON-RPC 与位置感知增量会话（2026-12-09）

**裁决**：
- L5 Tooling 增加 `LspServer`（Content-Length 帧、stdio/内存流）与 `DocumentSession`；
- `LineIndex` O(log L) 做 offset ↔ line/character；
- `completions_at` / `hover_at` / `definition_at` 支持不完整语法恢复；
- `vsl lsp` 启动 stdio server；诊断合并 L1 syntax + L3 semantic + L4 rules。


---

## VSL-D057 · 稳定 C ABI（`vsl_c` v1）与 `find_package(verySL)`（2026-12-09，2026-12-10 修订）

**裁决**：
- L5 新增 `src/c_api/include/vsl/vsl_c.h`（`VSL_C_ABI_VERSION = 1`），通过不透明句柄暴露 L0/L1（解析、打印、XXH3-64、VSLB/VSLD、只读模型遍历）与 L2–L5（`VslHost`、`.vsl Binding` + C 回调兜底、`export_lowered`）。
- 同时提供两个目标：
  - `verySL::vsl_c`：静态库，供零依赖嵌入；
  - `verySL::vsl_c_shared`：共享库，`VERSION 0.7.0` / `SOVERSION 1`，使用 `VSL_C_SHARED` / `VSL_C_EXPORTS` 与 hidden visibility。
- `CMakeLists.txt` 提供完整 `install()` / `verySLConfig.cmake`；独立纯 C 消费者 `vsl_m13_c_abi_consumer` 验证安装后 `find_package(verySL)` 的 static/shared 链接、Host demo 与往返。
- 共享库的跨平台导出/运行时加载仍以 CI 的 consumer 测试为准；不承诺未覆盖的编译器 ABI。

---

## VSL-D058 · LSP 语义高亮、跨文件引用/重命名、符号索引与请求取消（2026-12-09，2026-12-10 修订）

**裁决**：
- L3 `Workspace` 维护增量 `name_index_`（与 root shard 增删及 `restore()` 同步），支撑 `workspace/symbol` 与 `${` 未 `using` 跨包补全。
- `LspServer` 支持 `textDocument/semanticTokens/full`（10 类语义五元组）、跨文件 `textDocument/references` 与 `textDocument/rename`（仅替换精确标识符子区间）。
- 请求取消分两种执行模式：
  - `run()`：单线程同步；`$/cancelRequest` 只能取消尚未开始/已排队的请求；
  - `run_async()`：reader 线程接收消息，worker 线程执行；取消令牌可中断正在执行的请求，返回 `-32800 RequestCancelled`。
- `run_async()` 当前队列有默认 1024 上限（满了 reader 阻塞，不静默丢弃），worker 有异常兜底；仍无优先级/多 worker 配置。
- 新增 `editors/vscode/` 轻量前端插件壳连接 `vsl lsp`。

---

## VSL-D059 · 项目缓存 mmap 按需读取与 `prune` 清单一致性（2026-12-09）

**裁决**：
- `ProjectCache` 的 `.vslp`（project snapshot）与 `.vslc`（project bundle）统一采用 `vsl::wire::MmapFile` 零拷贝 offset 切片读取。
- `DocumentSession::scan_project` 在 snapshot miss 时打开一次 `ProjectCache::Bundle`（单次 mmap + offset table），按 content hash 按需解码单个分片，跳过已打开文档，避免重复 mmap/整包解码。
- `ProjectCache::prune(max_bytes, include_project)` 统一按 `mtime` 淘汰 per-file shard、preamble shard 与 `project/*.vslp`/`*.vslc`，并原子同步写回 `manifest.vslm` 与 `preamble.manifest.vslm`；`project/` 文件按 `project_key` 直接寻址，无独立 manifest，淘汰后按 miss 重建。

---

## VSL-D060 · 可选上层领域扩展定位（`extensions/ue_asset`）（2026-12-10）

**裁决**：
- 领域相关适配（如 UE5 `.uasset` 解析、Tagged Properties 解码、`.vsl` 声明式二进制 Codec Runtime、`UeAssetExtension`）严格放在 `extensions/ue_asset/`，通过 CMake 选项 `VSL_BUILD_EXTENSIONS` 控制，**禁止向 `src/` L0–L5 内核渗入任何领域概念**。
- `vsl-ue` 定位为可选扩展开发 CLI，不进入核心 `install()` 交付目标清单。


---

## VSL-D061 · Entry 级 Sema 缓存与当前性能边界（2026-12-10）

**裁决**：
- L3 新增 `SemaEntryCache`：按 top-level root Entry 的 Merkle hash 缓存 diags/evaluated/resolved/materialized/edges，并用 root 反向依赖闭包 BFS 失效。
- `analyze(..., entry_cache, precomputed_root_hashes)` 支持 replay clean roots，只重算 dirty roots；fresh `analyze()` 对照测试覆盖独立 root、A→B→C、未解析引用、删除依赖。
- 缓存环境键包括 `profile_generation`、`workspace_generation`、`eval_ctx_hash`、package、using。
- 当前边界：
  - 已把 workspace 变化从“清空整个文档 cache”改为“只失效 `has_workspace_ref` 的 shard”，并补跨文档测试；
  - 100k 平坦文档上，shard replay/分片开销仍可能高于 fresh analyze；LSP **默认关闭**（`set_sema_cache_enabled(false)`），API 保留给测试/实验；
  - 跨文档测试已补；Overlay、匿名/重名 root 仍需补强。
- 决断实验（2026-12-10，特征隔离 + 两条密度扫描）：
  - 深 Overlay / 深 `${ref}` 链：缓存赢 2.7–3.1x；
  - 扁平标量、decorator-only、typed-record-only、浅层共享引用：缓存输 1.36–2.1x。
  - 两个候选自动门控均被实测否决：decorator+ref 密度与胜负**反相关**；跨 root ref 密度到 1.0 仍输 1.53x。
- 结论：**不提供 auto 模式**；缓存是默认关闭的显式开关，胜负条件写进 docs/16 §5.4，由调用方按文档形态决定。保留 API 与 fresh-parse 对照测试。

---

## VSL-D062 · 四条版本轴与“核心不承载资产版本”（2026-12-10）

**裁决**：
- 明确区分：
  1. `FormatVersion`：VSLB 文件/线格式；
  2. `ProfileVersion`：L2 语义包；
  3. `DocumentVersion`：文档 schema；
  4. `AssetVersion`：上层领域载荷（UE/Host）。
- L0/L1 只承载 `FormatVersion`；不在 L0 Model 或 `.vsl` 文件头上增加通用 `asset_version`。
- VSLB 未知主版本拒绝；同主版本用 feature bits / section 跳过做前向兼容。
- `Profile` 的 `version` 目前是元模型字段，不是强兼容契约；真正的 `DocumentVersion` 由 Profile 定义（如 `@Version` / `Version` 字段），L3/L4 负责检查和迁移。
- `AssetVersion` 留在 Host；UE4/UE5 版本、`CustomVersion`、`ObjectVersion`、`CodecVersionContext` 继续放在 `extensions/ue_asset/`。
- 不做跨版本自动迁移；不兼容版本显式拒绝，迁移工具由 Profile/Host 提供。
- 详细设计见 `docs/versioning.md`。


---

## VSL-D063 · VersionStore / Lore 属于 L5，不属于 L0（2026-12-10）

**裁决**：
- verySL 当前没有 `IVersionStore` / Lore adapter；`ProjectCache` 是 content-addressed cache，不是版本库。
- VersionStore 应放在 L5 / optional extension，provider registry 支持 local/git/p4/svn/lore。
- 复用 VSLB/CAS、WorkspaceSnapshot、name index；新增 stable `AssetUid`/`EntryUid`、`abi_hash`、dependency-as-of、layer binding。
- 不把 revision/layer/Lore 语义放进 L0 Model 或 `.vslb` header。
- 设计见 `docs/version-store.md`。


---

## VSL-D064 · VersionStore V0：自增 revId + vcs_ref，内容寻址 CAS（2026-12-10）

**裁决**：
- L5 新增 `src/vcs/`（目标 `vsl_vcs`），实现 `IVersionStore` + `VersionStoreRegistry`；默认 provider 为 `local`（目录），外部 provider（git/p4/svn/lore）通过 registry 注册，不改核心。
- revision 身份：**本地自增 `rev_id` 作主键，`vcs_ref` 存外部标识**，`parent_id`/`parent_ref` 串成链。as-of 查询走本地 id，接外部 VCS/Lore 时只换 provider。
- blob 为 VSLB，内容寻址（XXH3-64）；相同内容同 hash、不新增 CAS 条目。
- V0 范围：commit / resolve / resolve_ref / list_revisions / read_blob / list_files / history。
- V0 不做：依赖 as-of、ABI hash/gate、rename lineage 解析、Lore layer、跨进程文件锁；`export_hash` 恒为 0。
- 设计见 `docs/version-store.md`，测试 `vsl_m14_vcs`。


---

## VSL-D065 · 稳定实体身份用显式 `@Uid`，不派生路径身份（2026-12-10）

**裁决**：
- L2 bootstrap 新增内建 decorator `Uid`（`@Uid{ id = "..." }`，`id` 必填）。分类即 Type，不新增关键字。
- L3 新增 `UidIndex`：索引 Model 内实体的显式 UID 与 canonical path，双向可查；路径命名规则与 scope tree 一致（重名加序数、无头 Entry 用 `#N`）。
- **不派生隐式 UID**：路径派生的身份无法在 rename 后保持稳定，假装它是稳定身份会误导 rename lineage 与依赖 as-of。`EntityId::explicit_uid` 明确区分。
- `UidIndex::detect_renames(before, after)` 按 UID 比对两个 revision：同 UID 路径变 = Renamed，新增 UID = Added，消失 = Removed。纯值变更与重排都**不**报 rename。
- 这是 G5（ABI hash）与 G6（依赖 as-of）的前置。


---

## VSL-D066 · ABI hash 只覆盖接口契约，值默认排除（2026-12-10）

**裁决**：
- L3 新增 `abi_hash(model, opts)` / `abi_entities` / `classify_change`。
- ABI 覆盖：package path、canonical path、显式 UID、声明类型、type-arg 形状、参数形状、tail kind 与 typed tail 的类型名、decorator 类型名与 bag **字段名**。
- ABI 排除：标量/字符串值、decorator bag **值**（默认）、span、源文本、注释。
- 值是否属于契约由 Profile 决定，因此提供 `AbiOptions::include_decorator_values` / `include_values` 显式开启，不在核心硬编码。
- `classify_change` 把变更分为 Identical / Cosmetic / Breaking，直接服务 ABI gate。
- 路径遍历复用 `walk_entries`（与 `UidIndex` 共用），保证与 `Graph` 路径一致。


---

## VSL-D067 · 运行时编译算子优先于声明式 Binding（2026-12-10）

**裁决**：
- L4 新增 `ICompileOp` + `CompileOpRegistry`：按稳定 `id()` 注册/卸载，按 `priority()` 排序（数值小者先，id 兜底定序），`generation()` 供缓存失效。
- L5 新增 `emit_with_ops`：先询问已注册算子，算子声明 `handled` 即采用；否则回退到声明式 `.vsl` `Binding` / `FallbackEmitFn`。
- 因此 Host 可以**覆盖** Profile 里的 `.vsl` 映射而不必改 Profile。
- `matches` 与 `apply` 分离：一个算子可以匹配但不处理（`handled=false`），调用方必须继续回退，避免「匹配即接管」造成的静默吞节点。
- `emit_with_bindings` 行为保持不变；空 registry 下 `emit_with_ops` 与之一致。


---

## VSL-D068 · perf counter 默认关闭、并行 for_each 捕获异常（2026-12-10）

**裁决**：
- `vsl::perf`：`VSL_PERF=1` 环境变量门控；`enabled()` 缓存为一次 bool 检查，counter 更新全部在其后，关闭时常态开销仅为该检查。`report()` 汇总输出。
- counter 注册无条件（名字表稳定），只有累加受门控。
- `vsl::parallel::for_each(n, threads, fn)`：索引按连续区间分发；`n` 低于 `kInlineThreshold` 或 `threads==1` 时在调用线程内联执行，避免池开销。
- **异常必须捕获**：某索引抛异常不得终止进程，也不影响其他索引；错误按索引顺序汇总到 `ParallelResult::errors`。线程池内的未捕获异常会直接 terminate，因此这条是硬要求。
- 支持库 `vsl_support` 不依赖任何上层。


---

## VSL-D069 · JSON 桥必须 model-hash 可往返（2026-12-10）

**裁决**：
- 新增 L1-JSON codec（`vsl_json`），仅依赖 L0，与 text / wire 并列。
- `to_json` 覆盖参与 `model_hash` 的全部内容：package、usings、entries、containers、tails、values、types、refs、parts、mounts。span 与源文本排除（不参与哈希）。
- 往返要求是**硬约束**：`from_json(to_json(m))` 必须 `hash_model` 相等且 `structural_equals`；编码必须确定性（重复编码字节一致、对象键序稳定）。
- 畸形输入必须拒绝而非静默接受：根非对象、缺 package、ref scope 未知、tail kind 未知等一律返回错误。
- JSON 值层保持插入序（不用 map），保证 diff 友好。


---

## VSL-D070 · 依赖边解析到规范路径，跨包保留原文（2026-12-10）

**裁决**：
- L5 新增 `vcs::extract_dependencies` / `vcs::TemporalIndex`。
- 依赖边覆盖 using / head / type / value / eval / decorator 六类引用。
- **本地引用必须解析为规范路径**（镜像 L3 scope 规则：None 向上逐层查找、Self/Outer/RelParent/Abs 各自起点），否则 as-of 查询无法按路径匹配。
- 跨包引用无法在单文档内解析，保留 ref 原文并置 `resolved=false`，不假装已解析。
- `TemporalIndex` 按 revision 记录边与 UID 索引；as-of 查询取 `rev_id` 之下最新的 revision；`resolve_uid_as_of` newest-first 扫描，从而跟随 rename；`rename_revisions` 列出路径发生变化的 revision。
- 依赖 G4 的显式 `@Uid`：无 UID 的 Entry 无法被时间旅行跟随。


---

## VSL-D071 · VFS tombstone 只遮蔽视图，不改写底层 layer（2026-12-10）

**裁决**：
- L5 新增 `vcs::MountedVfs`：多层 overlay，高 priority 遮蔽低 priority。
- **tombstone 只存在于 VFS 视图**：删除路径不得改写只读底层 layer 的内容，否则 overlay 失去可丢弃性。底层 revision 仍可读回原文件。
- 写入落到最高 priority 的可写 layer，生成新 revision 并推进该 layer 的 pin；重新写入同一路径会清除 tombstone。
- `revision == 0` 表示跟随分支 head，非 0 即为 time-travel 读。
- 无可写 layer 时 `write` / `remove` 必须报错，不得静默丢弃。


---

## VSL-D072 · Artifact pack 自包含，跨层去重只做 CAS 记账（2026-12-10）

**裁决**：
- L5 新增 `vcs::build_pack` / `PackStore` / `ArtifactRegistry`。
- pack **自包含**：header + blob 表 + entry 表 + path 表 + payload，包内相同内容只存一份。
- 跨层去重在 V0 只做**共享 CAS 记账**（同 digest 不重复存入 CAS），pack payload 仍是每层自包含；不假装已实现跨层物理去重。
- `PackStore` 是只读 `IVersionStore`，只呈现一个合成 revision；`commit` 必须报错而非静默丢弃。
- GC 是 mark-and-sweep：被任一存活 artifact 引用的 pack 及其 blob 保留，其余回收。
- pack 解析必须在 `reserve` 之前校验 section 边界，畸形 count 不得触发巨额分配。
- `PackStore::from_bytes` 改名以避免与 `IVersionStore::open` 重载歧义。


---

## VSL-D073 · 列式 bake 的 rebuild 产物是结构片段，不保证可打印（2026-12-10）

**裁决**：
- L0 新增 `bake_columns` / `rebuild_from_columns` / `ColumnarTable`。
- bake 要求**同构**：每行字段集合一致、每字段跨行值类型一致，否则报错拒绝，不做静默补默认值。
- 全列同值时标记 `constant` 并只保留一个值（constant-default elision），`stored_bytes` 因此小于 `logical_bytes`。
- `rebuild_from_columns` 的产物是**结构片段**，用于往返表格（重新 bake 得到相同列）；**不保证可打印为规范源码**：headless 根 Entry 携带 block 时 printer 会输出 flow 连接词，parser 会拒绝。需要打印时须先包进具名 typed Entry。
- 列访问器越界返回默认值，不越界访问。

---

## VSL-D074 · 元信息分组挂载，复用声明不占对象名

**背景**：内联项与引用分别打印会打乱顺序；用普通对象承载元信息定义会影响根条目、同名解析和匿名序号。

**裁决**：内联统一为 `@[...]`，单引用保留 `@!Name`，列表内引用写 `!Name`。顶层 `!Name = [...]` 与 `!0 = [...]` 在独立名字空间声明。前向引用合法，数字仅限文件内，外部命名引用使用显式绝对路径。此项取代先前记录中互斥的元信息拼写和查找约定。

**后果**：旧内联文本必须迁移。规范打印不按分类或引用重排，独立声明集中输出在普通条目之后；二进制必须保留声明和引用关系，不能只保存展开结果。

---

## VSL-D075 · 对象按名称、列表按位置，统一前置挂载

**裁决**：根及 `{}` 中普通成员具名且唯一，声明次序保留，禁止同层隐式覆盖。`[]` 容许同名和匿名项，按全体元素的零基位置 `#N` 寻址；单元素列表也不解包。`=> [...]` 用于顺序体。原先的同名序号不再适用。元信息只用前置 `#[...]`，单引用也写 `#[!Name]`，`@` 预留。声明及元信息命名空间沿用 VSL-D074。

**后果**：迁移列表引用要先在旧树定位目标，再取其真实位置。模型遍历、补丁及 VSLB 索引共享地址段语义；列表位置不是跨重排的稳定身份。是否能复用旧索引与补丁不能只根据模型哈希判断。详见[寻址规范](spec.md#31-统一寻址unified-addressing)。
