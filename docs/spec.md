# 12 · verySL 规范：统一寻址与分组元信息

> 基于 v0.7 结构模型，已更新为对象唯一键、列表位置寻址及前置元信息组。主文法见 [verysl.ebnf](../grammar/verysl.ebnf)，旧语法仅作演进参照。

---

## 1. 范围

v0.7 定义：

- 文本语法（`.vsl`）与规范化 printer 的等价类；
- 结构模型 `Entry / Container / Mount`；
- quoted ident 的词法；
- decorator 的位置、归属、分隔与错误；
- 与 VSLB 的模型映射约束（二进制格式本身仍见 [wire-format.md](wire-format.md)）。

v0.7 **不**定义：类型相容算法、Profile 字段表、规则展开、执行语义、模块加载顺序、分类命名空间的最终拼写。

---

## 1.1 统一 Entry 与对象模型

**Entry** 是结构节点。它是否必须具名、怎样寻址，取决于所在容器，而不是类型、宿主或当前同名节点的数量。

```text
Entry {
    head?      // 身份：bare / quoted / path / frame target（可省略，如裸 <- Result）
    type?      // 类型：Doc、Theme、Widget、Int...
    params?    // 参数容器 (...)
    tail?      // 绑定/关系/体（: / = / <- / -> / <-> / => / block）
    mounts[]   // 描述：#[Type{...}]、#[{...}]、#[!ref]
    scope      // package / namespace / 所在容器
}
```

- **任何 Entry 都可以带 meta**：包括命名声明、执行流匿名调用、裸箭头 `<-`、值位内联调用（`EntryValue`）以及 `package`/`using` 帧。
- **纯标量/裸引用值不能带 meta**：`1`、`"hi"`、`Foo`（单独出现在值位）不是 Entry。
- 文档普通根与对象 `{}` 的直接成员必须具名且各自唯一；对象保留书写顺序，重排不改变成员名称。重复声明是错误，不表示覆盖。
- 列表 `[]` 的元素可具名、重名或匿名，地址一律按全部元素的零基位置生成。元素头部不是列表中的路径键。
- `()` 的参数、元信息载荷、类型表达式和箭头目标有各自的语法，不自动成为对象成员。
- **No meta on meta**：挂载载荷是纯数据，内部禁止嵌套挂载（E0130）。

### 语法映射

| 语法 | 模型归属 |
|---|---|
| `#[Doc{...}]` | 下一个 Entry（或紧随的值位内联调用）的 meta |
| `#[!theme]` | 仅引用一个元信息声明，前置绑定宿主 |
| `X : T { ... }` | 命名 Entry X，type T，members = body |
| `X = 1` / `X : T` / `X <- Y` | 命名 Entry X（声明或关系） |
| `PrintString { ... }` | 在顺序体中是按位置寻址的调用 Entry，可带前置 meta |
| `<- Result` | 裸返回 Entry（以 `#N` 寻址），可带前置 meta |
| `A <- #[Layout{...}] Mul { ... }` | 值位内联调用 Entry（`EntryValue`），前置 meta 归属 `Mul` |
| `1` / `"hi"` | 纯标量 Value，不是 Entry，不能带 meta |
| `package /x` / `using /x` | 帧 Entry；前置 meta 绑定到目标 ref |
| `Doc : Type { ... }` | 类型/分类 Entry |
| `!theme = [Theme{ ... }]` | 顶层元信息声明，不是普通对象 |

### 核心规则

1. **对象按名称、列表按位置**：`Panel.Title` 访问命名成员；`Run.#1` 访问第二个列表项。
2. **纯标量/裸引用不能带 meta**：`1`、`"hi"`、类型位置 `T` 不能挂 decorator。
3. **组合**：同一 Entry 可叠加多个 decorator；同类型按 Type `merge` 合并；引用可多个。
4. **嵌套**：Container 内的成员各自是独立 Entry；父 meta 不继承给子。
5. **No meta on meta**：元信息载荷内部不能再挂载。
6. **边对象化（可选）**：`X <- Y` 的前置 meta 归属该 Entry（`X`）；若需要独立的“边身份”（如边自身带属性/多条平行边），可写成命名 `link : Edge { from = X, to = Y }`。
7. **引用是关联**：`#[!theme]` 指向元信息声明，不是复制，也不是实例级 delta。

---

## 2. 分组元信息

分类仍为普通 Type。`#[...]` 只可前置。`@` 预留；规则字符串中的字符不受此限制。元信息声明与普通对象分离，语法不依赖同名对象是否存在。详见[元信息规范](metadata.md)。

---

## 3. 词法：quoted ident

```ebnf
name   = IDENT | QIDENT ;
QIDENT = "`" { any-char-except-newline | "``" } "`" ;
```

规则：

1. quoted ident 用**反引号**包裹，不是双引号；双引号是 STRING。
2. 开闭反引号必须成对；空 `` `` `` 或未闭合 → E0107。
3. 内容不能含裸换行；换行即未闭合。
4. 内部反引号用**双反引号** `` `` `` 转义。
5. 没有反斜杠转义：`` `A\nB` `` 是字面 `A\nB`（反斜杠 + n）。
6. quoted ident 是**一个原子 segment**：内部的 `.` `/` `#` `@` 空格都是字面字符。
7. 索引始终是独立路径段。`` `A.B`.#2 `` 访问名为 `A.B` 的列表的第三项；`` `A.B#2` `` 是一个名称。
8. 可作 head、ref 段、field name、type name、参数名。
9. `quoted` 标记进入模型；printer 保留，避免 `A.B` 与 `` `A.B` `` 互改。
10. 空字符串 `""` 是合法值，不是 ident；`"Health" : T` 不能作 head。

```vsl
`A.B`          // 单段 "A.B"
A.B            // 两段 A、B
`A B`          // 单段 "A B"
`A``B`         // 单段 "A`B"
`A\B`          // 单段 "A\B"
Label = "Health" // 字符串值，不是 ident
```

### 3.1 统一寻址（Unified Addressing）

普通文本引用、L0 Diff/Patch 路径、VSLB `INDX` 索引共用树状寻址规则（VSL-D075）；元信息声明另有独立名字空间：

```ebnf
ref      = abs-ref | rel-path | self-ref | outer-ref | bare-ref ;
abs-ref  = "/" path-body ;
rel-path = ( "./" | "../" { "../" } ) path-body ;
self-ref = "." member-body ;
outer-ref= ".." member-body ;
bare-ref = path-body ;

path-body   = seg { ( "/" | "." ) seg } ;
member-body = seg { "." seg } ;
seg         = name | "#" decimal-id ;
decimal-id  = "0" | digit1-9 { digit } ;
```

#### 前缀分工（`.` 系列 vs `/` 系列）

| 写法 | 语义 | 典型用途 |
|---|---|---|
| `/A/B/C` | **根绝对路径** | 跨包、跨文件、全局命名空间、`package`/`using`、L0 规范地址 |
| `./A/B` | **当前包/命名空间相对路径** | 同包内兄弟模块/子命名空间相对寻址 |
| `../P`、`../../P` | **精确逐层向上相对路径** | 沿逻辑层级向上退 N 层，不按物理目录跳转 |
| `.Member` | **当前对象/块成员（self）** | 仅查当前作用域自身成员；在枚举目标槽位下，L3 可按声明类型解析为枚举成员（parser 零语义） |
| `..P` | **智能外层/祖先查找** | **跳过当前 self**（避开同名遮蔽），沿父作用域链向上找最近的祖先成员 `P` |
| `Health` | **作用域链查找** | 从当前作用域开始，沿父链向上查找（self → parent → …） |
| `A.B` / `A/B` | **树内子级导航** | `/` 偏命名空间/容器路径，`.` 偏成员/端口访问；L0 规范化地址统一为一棵树 |
| `Rows.#2` / `Rows/#2` | **列表位置** | 选择第三项；有名与无名项一起计数，不按名称分组 |

#### 规则

1. **禁止 `...P`**：不再提供三个及以上点的祖先链语法（E0115）；智能向上找用 `..P`，精确向上退多层用 `../../P`。
2. **`.` 与 `/` 各司其职，但模型归一**：
    - `.Member` 面向当前对象自身（self）或上下文枚举；`..P` 面向跳过 self 的外层祖先；
    - `/Member`、`./Member`、`../Member` 面向命名空间/层级树的精确路径导航；
    - 模型遍历、Diff 与 `INDX` 使用相同的地址段。例如 `/demo/graph/Compute/#0/A`，补丁可省略包前缀。
   - 对普通树内导航，`Rows.#2` 与 `Rows/#2` 都解析为同一个列表位置；这不表示 `.` 与 `/` 在所有引用前缀和作用域语义中都可以互换。源码示例优先采用“命名空间用 `/`、成员用 `.`”的书写约定；Wire、Diff 与 `INDX` 的规范化地址统一使用 `/`，因此写作 `/List/#2`。
3. **parser 零语义**：`.X` 词法上只是 `self-ref`；它绑定当前对象成员还是目标枚举值，由 L3 按声明类型判定。
4. **quoted ident 是原子**：`` `A.B` `` 内的 `.` `/` `#` 都是字面字符；`` `A.B`.C `` 是“quoted `A.B` 的成员 `C`”。
5. **元信息单独寻址**：`#[!theme]`、`#[!0]` 只查本文件元信息声明。跨文档需显式使用 `#[!/std/meta/theme]`，数字不能跨文档。

#### 对象与列表

```vsl
package /demo/scene

Scene {
    Items = [
        Actor { Name = "One" }
        { Name = "Two" }
        Actor { Name = "Three" }
    ]
    Matrix = [[10, 20], [30, 40]]
}
Selected = Scene.Items.#2.Name
Cell = Scene.Matrix.#1.#0
```

`Selected` 引用 `"Three"` 所在的成员，其目标地址为 `/demo/scene/Scene/Items/#2/Name`。`Cell` 引用 `30` 所在的列表项。`Scene.Items.Actor` 不能按列表头部查找；`Scene.#0` 不能对对象取位置。`Items#2` 不再是合法路径段。访问列表本身不写索引；即使列表只有一个元素也不能省略元素的 `.#0`。列表插入和重排可改变位置，不保证跨版本身份。

#### 作用域查询

```vsl
A : Node {
    RootTag : Text = "root"
    Health  : Int  = 100

    B : Node {
        Health : Int = 200

        C : Node {
            Health : Int  = 300
            self   : Int  = .Health       // C.Health (300)
            outer  : Int  = ..Health      // B.Health (200，跳过 C 向上找最近)
            ancest : Text = ..RootTag     // A.RootTag（智能向上跨层命中）
            exact  : Int  = ../../Health  // A.Health (100，精确退两层)
            chain  : Int  = Health        // C.Health (300，当前优先)
        }
    }
}
```

---

## 4. decorator

### 4.1 形态

```ebnf
prefix-decorators = decorator { [ "," ] decorator } ;
decorator         = "#" , metadata-list ;
metadata-decl     = "!" , metadata-name , "=" , metadata-list ;
metadata-name     = name | decimal-id ;
decimal-id        = "0" | digit1-9 , { digit } ;
metadata-ref      = "!" , ( metadata-name | "/" , name , { ( "/" | "." ) , name } ) ;
metadata-list     = "[" , { NEWLINE } , metadata-item , { metadata-sep , metadata-item } , [ metadata-sep ] , "]" ;
metadata-sep      = "," , { NEWLINE } | NEWLINE , { NEWLINE } ;
metadata-item     = metadata-ref | block | ref , [ block | list | "(" , [ value ] , ")" ] ;
```

`#[...]` 挂载有序、非空的元信息组。`!name = [...]` 和 `!0 = [...]` 只在文档顶层声明，允许前向引用，通常集中放在文件末尾，不占用普通对象名。

- 组内可写裸标记、单值、对象、列表、匿名对象或引用，如 `#[ReadOnly, Align(16), Doc{ text = "HP" }, Choices[1, 2], { unit = "pt" }, !theme]`。
- 引用不带参数；载荷内部不得再次挂载。分类名是 Type ref；元信息引用只解析独立声明，不回退到普通对象。
- 详细声明、作用域和迁移规则见[元信息规范](metadata.md)。

### 4.2 位置

```text
[prefix decorators]  entry
```

- **分类 decorator 只能前置**（挂到紧随其后的 Entry，含值位内联调用 `EntryValue`）。
- 引用和内联项都只能放在前置组内。
- **前置区允许内联项与引用交错**。格式化时统一前置，保持相对顺序。
- prefix 可以跨行、空行、注释；绑定到**同层下一个 Entry**（或帧 `package`/`using`）；边界前无宿主 → E0133。
- 纯标量/裸引用值不能作为 decorator 宿主（E0133）。

### 4.3 前置分隔

```vsl
#[Doc{ text = "HP" }, !theme, Range{ min = 0 }]
Health : Int = 100

!theme = [{ color = "#FF8800" }]
```

- 组内元信息用逗号或换行分隔，可在 `]` 前保留尾逗号。多个前缀之间可用空格、换行或逗号。
- 空行/注释允许；最后一个 decorator 后直接接宿主 Entry，不允许悬空逗号直连宿主（E0136）。

### 4.4 分隔符层级

| 位置 | `,` | `;` / NEWLINE |
|---|---|---|
| prefix decorators | 可选分隔（等价空格/换行） | 换行可跨行绑定下一个 Entry |
| entry 序列 | 同层连续 entry 分隔 | statement 边界 |
| list / params | 自然软分隔 | 等价换行 |
| annotation payload | 纯数据，无 decorator | 纯数据 |

- `;` 与换行可以结束宿主，后面可另起下一组前缀。

---

## 5. 描述规则（Entry wrapper）

### 5.1 宿主

| 写法 | 宿主 |
|---|---|
| `X` / `X : T` / `X = 1` / `X : T = 1` | X |
| `X { ... }` / `X => { ... }` / `X => [...]` | X |
| `X <- Y` / `X -> Y` / `X <-> Y` | X（连接 Entry） |
| `F(A)` | F（A 是 params 层的独立 Entry） |
| `PrintString { ... }` | 顺序体中的调用 Entry（地址段 `#N`） |
| `<- Result` | 裸返回 Entry（地址 `#N`） |
| `A <- #[Layout{...}] Clamp { ... }` | 值位内联 EntryValue `Clamp` |
| `{ ... }` / `[ ... ]`（列表元素） | 匿名 Entry |
| `package /x` / `using /x` | frame Entry，目标 ref |
| `theme : Theme { ... }` / `Doc : Type { ... }` | 该 Entry |
| `1` / `"hi"` / 值位裸引用 `Foo` | 无（E0133；纯标量/裸引用不是 Entry） |

- decorator 属于 Entry；不进入 params / type / value / body。
- params / body 里的 Entry 各自独立描述；父描述不继承给子。
- 值位内联 EntryValue 有**自己的 mounts**；前缀 decorator 归它，不归外层连接。
- 后置位置仅允许纯引用形态的 `#[!ref]` 组（如 `X = 1 #[!Common]`），按源码顺序追加在已有前置项之后；非引用项后置报 E0135。
- decorator 不嵌套；`#[A, B] X` 是平级两项，都描述 X。

### 5.2 层级

```vsl
#[Doc{ text = "Panel" }, !layout]
Panel : Widget {
    #[Doc{ text = "Title" }]
    #[!theme]
    Title : Text = "Hi"
}

!layout = [{ gap = 8 }]
!theme = [Theme]
```

- 外层 `#[Doc]` → Panel。
- 内层 `#[Doc]` / `#[!theme]` → Title。
- 同组的 `!layout` → Panel。
- decorator 不跨 `{}` / `[]` / `()` 绑定；边界前无 host → E0133。

### 5.3 不是宿主

- 纯标量/字符串：`1`、`"hi"`；值位裸引用 `Foo`（没有 params/tail）不是 Entry → E0133。
- 类型位置 `X : T` 的 T 不是 Entry。
- annotation payload 内的成员是纯数据，不是 Entry（E0130）。
- `X <- Y #[Doc{...}]`：trailing 分类 → E0135；它不会归给 Y。
- `X <- #[Doc{...}] Y`：Y 是裸引用值，不是 EntryValue → E0133；要挂 meta，写成 `X <- #[Doc{...}] Y { ... }`（EntryValue）或命名 Y。
- `package` / `using` **是**宿主，不是“不是宿主”的例外。

### 5.4 Entry 是唯一描述单元

v0.7 的底层统一是 **Entry**：

```text
Entry {
    head?      // 命名 Entry 的身份；可省略
    type?      // 类型
    params?    // 参数容器
    tail?      // 绑定/关系/体
    mounts[]   // decorator/ref
    scope      // package / namespace / 所在容器
}
```

- 对象成员的地址段是名称，列表中所有 Entry 的地址段是 `#N`。
- **任何 Entry 都可以带 meta**：命名声明、执行流匿名调用、裸箭头 `<-`、值位内联 EntryValue、frame。
- **纯标量/裸引用值不是 Entry**：`1`、`"hi"`、值位 `Foo` 不能带 meta（E0133）。
- **组合**：同一 Entry 多个 decorator；同类型按 Type `merge`；引用可多个。
- **嵌套**：Container 内的成员各自是独立 Entry；父 meta 不继承给子。
- **No meta on meta**：元信息载荷不允许嵌套挂载（E0130）。
- **边对象化（可选）**：`X <- Y` 的 meta 归 Entry X；需要独立边身份时，写命名 `link : Edge { from = X, to = Y }`。

### 5.5 执行流、匿名 Node 与值位内联调用

在蓝图、工作流、状态机等执行流场景中，大量节点是**无需用户起名的调用语句或裸返回**，且 round-trip 必须承载布局坐标（`#[Layout]`）、GUID、断点、注释等元信息。

`{}` 对象与 `[]` 列表本身都保留声明顺序。`=>` 作为 `tail` 形态（`body = "=>" , ( block | list )`），用于把 Entry 的头部/参数与体显式挂接起来，核心语言不做隐式执行：

- 命名体 `=> { ... }` 遵守对象规则（成员具名且唯一）；
- 顺序体 `=> [...]` 复用列表规则，允许重复/匿名调用和裸返回（如 `<- Target`），条目按 `#N` 寻址。

前置分组仍归属紧随的 Entry。

```vsl
ComputeArmor(Agility: Int, Base: Int) => [
    #[Layout{ x = 100, y = 200 }]
    PrintString { InString = "Start" }

    #[Layout{ x = 300, y = 200 }]
    Temp <- Add { A <- Agility, B <- #[Layout{ x = 220, y = 260 }] Clamp { V <- Base, Min = 0, Max = 100 } }

    #[Layout{ x = 500, y = 200 }]
    <- ComputeArmor.#1
]
```

#### 归属规则（零歧义）

1. `PrintString` 的前置 `#[Layout]` 挂到此次调用，地址为 `ComputeArmor.#0`。
2. `Temp <- Add { ... }` 带头部 `Temp`，地址仍为 `ComputeArmor.#1`。
3. 裸返回本身是第三项 `ComputeArmor.#2`，引用第二项 `ComputeArmor.#1`。
4. `B <- #[Layout{...}] Clamp { ... }` 中的前置组归右侧 `Clamp`。
5. **坚持不采用后置最近对象归属**：`X <- Y { ... } #[Doc{...}]` 依然禁止（E0135）；内联 meta 一律前置在 `Y` 之前。
6. **需要独立边身份时**：若需要给一条边本身附带独立属性，仍可写成命名 `Edge` Entry（如 `e1 : Edge { from = add.sum, to = mul.a }`）。

---

## 6. 分类、定义、类型

- 分类是普通 Type：

```vsl
Doc : Type {
    fields = [
        { name = "text", type = Text }
        { name = "i18n", type = I18n }
    ]
}

Theme : Type {
    base = [Doc]
    fields = [ { name = "color", type = Color } ]
    open = true
    merge = deep
}
```

- 元信息声明独立于普通对象，可定义复用组：

```vsl
!theme = [Theme{ text = "主题", color = "#FF8800" }]
```

- `#[!theme]` 在单文件模式引用本文件声明，在包级链接时可引用同包分片的命名声明。跨包使用绝对路径，例如 `#[!/std/meta/theme]`。数字声明始终限于本文件。
- 四个示例分类是 `Meta` / `Supplement` / `Info` / `Annotation` 四个 Type。
- 没有 `meta {}` 块，没有 `Category` 关键字。
- 新分类 = 新 Type；扩展 = `base` 或同名 Type 版本合并。
- 同一 Entry 上同类型 decorator 按 Type 的 `merge` 合并；冲突 E0306。

### 6.1 类型继承与实例化

v0.7 有 **类型级继承** 和 **类型实例化**，但语义在 Profile/L3，不在 L1：

```vsl
Doc : Type {
    fields = [
        { name = "text", type = Text }
        { name = "i18n", type = I18n }
    ]
}

Theme : Type {
    base = [Doc]
    fields = [ { name = "color", type = Color } ]
}

theme : Theme {
    text = "主题"
    color = "#FF8800"
}
```

- `Theme` 的 `base = [Doc]` 是类型继承的**声明数据**；
- `theme : Theme` 是类型实例化：创建一个 type 为 Theme 的 Object；
- L1 只记录 `base` / `fields` / 实例数据；L3 才解释继承、字段集、校验。

### 6.2 对象原型 / 原型链

v0.7 **没有对象级原型链**。

- `#[!theme]` 仅指向元信息声明 `!theme`，不会引用或继承普通对象 `theme`；
- `theme2 : Theme = theme { ... }` 这种“以对象为原型 + override”不在 v0.7；
- Object 没有 `prototype` 字段，也没有属性查找沿原型链委托的规则；
- 没有对象级 base/delta 合并；要复用，优先用 Type 的 `base` 定义新类型，或定义新实例。

如果未来确实需要 prototype-like 复用，建议放在 L4/Profile：

```vsl
themeDark : Theme {
    base = theme          // Profile-level data，不是 L1 继承
    color = "#000000"
}
```

- `base = theme` 是一个数据字段/引用；
- 由 L4 的 merge 规则解释，不改变 L1 对象模型；
- 不给 Object 加隐式原型链，避免环、查找、VSLB delta 的复杂度。

**结论：**

| 能力 | v0.7 |
|---|---|
| Type 继承 | ✅ 语法可表达；语义 L3 |
| Type 实例化 | ✅ `theme : Theme { ... }` |
| 元信息引用 | ✅ `#[!theme]`（引用独立声明，不是对象继承） |
| Object 原型链 | ❌ |
| Object clone / overlay | ❌；L4 可用 `base` 数据 |
| 原型属性查找 | ❌ |

---

## 7. meta 内没有 meta

- 元信息载荷是纯数据，递归禁止再次挂载（E0130）。
- `#[Doc{ i18n = { lang = "zh" } }]`：`i18n` 是字段，不是 `#[i18n]`。
- 普通数据对象（不是 annotation payload）的 ident 成员仍可按 body 规则带 decorator。
- 因此不存在“meta 的 meta”；层级用数据对象表达。

---

## 8. 完整 EBNF

> 唯一规范文法源见 [`grammar/verysl.ebnf`](../grammar/verysl.ebnf)，正式规范见 [`reference-spec.md`](reference-spec.md)。下文仅作快速摘录。

```ebnf
document        = { frame } { member | metadata-decl } EOF ;
frame           = [ prefix-decorators ] ( "package" | "using" ) package-path NEWLINE ;
package-path    = "/" name { ( "/" | "." ) name } ;

member          = [ prefix-decorators ] head [ params ] [ tail ] ;
entry           = member | [ prefix-decorators ] tail ;

prefix-decorators = decorator { [ "," ] decorator } ;

decorator         = "#" , metadata-list ;
metadata-decl     = "!" , metadata-name , "=" , metadata-list ;
metadata-name     = name | decimal-id ;
decimal-id        = "0" | digit1-9 , { digit } ;
metadata-ref      = "!" , ( metadata-name | "/" , name , { ( "/" | "." ) , name } ) ;
metadata-list     = "[" , { NEWLINE } , metadata-item , { metadata-sep , metadata-item } , [ metadata-sep ] , "]" ;
metadata-sep      = "," , { NEWLINE } | NEWLINE , { NEWLINE } ;
metadata-item     = metadata-ref | block | ref , [ block | list | "(" , [ value ] , ")" ] ;

head            = ref [ "<" type-arg { "," type-arg } [ "," ] ">" ] ;
params          = "(" [ param { sep param } [ sep ] ] ")" ;
param           = entry ;

tail            = ":" type [ "=" value | block | list | body ]
                | "=" value
                | "<-" value
                | "->" [ arrow-target ] [ block ]
                | "<->" ref
                | body
                | value ;
body            = "=>" ( block | list ) ;

value           = literal | ref | eval-ref | block | list | entry-value ;
eval-ref        = "${" ref "}" ;
entry-value     = [ prefix-decorators ] ref [ "<" type-arg { "," type-arg } [ "," ] ">" ]
                  ( block | list | params ) ;
literal         = INT | FLOAT | STRING | "nan" | "inf" | "-inf" ;

block           = "{" [ member { sep member } [ sep ] ] "}" ;
list            = "[" [ entry { sep entry } [ sep ] ] "]" ;
sep             = "," | ";" | NEWLINE ;

arrow-target    = ref | list ;

type            = type-head { "<" type-arg { "," type-arg } [ "," ] ">" } ;
type-head       = ref
                | "[" elem-type "]" [ "[" INT "]" ]
                | "(" [ type { "," type } ] ")" [ "->" type ] ;
elem-type       = type [ "{" field-name { "," field-name } [ "," ] "}" ] ;
type-arg        = type ;
field-name      = name ;

ref             = abs-ref | rel-path | self-ref | outer-ref | bare-ref ;
abs-ref         = "/" path-body ;
rel-path        = ( "./" | "../" { "../" } ) path-body ;
self-ref        = "." member-body ;
outer-ref       = ".." member-body ;
bare-ref        = path-body ;

path-body       = seg { ( "/" | "." ) seg } ;
member-body     = seg { "." seg } ;
seg             = name | "#" decimal-id ;
name            = IDENT | QIDENT ;

QIDENT          = "`" { any-char-except-newline | "``" } "`" ;
IDENT           = ( letter | "_" ) { letter | digit | "_" } ;
```

### 8.1 结构规则

1. quoted ident：反引号成对、无裸换行、内部 `` `` `` 转义、空/未闭合 E0107；原子 segment。
2. prefix decorator 可以跨行/空行/注释；绑定同层下一个 Entry（含匿名 Entry / EntryValue / frame）；边界前无 host 或遇到纯标量/裸引用 → E0133。
3. 内联/分类挂载只能前置；后置位置仅允许纯引用形态的 `#[!ref]` 组，否则报 E0135。
4. 根及对象成员具名且唯一；列表内使用位置，不要求名称唯一。
5. 前置组之间可用 `,` 分隔，悬空逗号 → E0136。
6. `;` 或换行可分隔 Entry。
7. 前置区可自由交错内联项与引用；规范化不得重新排序。
8. 任何 Entry 都能被包裹（命名或匿名）；纯标量/裸引用/类型位置不能；否则 E0133。
9. 元信息载荷纯数据，内部禁止嵌套挂载（E0130）。
10. 分类是普通 Type；没有 meta block/Category；四族是 Type。
11. 同类型 decorator 按 Type 的 merge；冲突 E0306。
12. 元信息引用使用独立名字空间，允许前向与后向引用；未定义、重名、循环均为错误。

---

## 9. 诊断（v0.7 新增/变更）

| code | 条件 |
|---|---|
| E0104 | 普通根或对象成员缺少名称 |
| E0107 | quoted ident 为空或未闭合 |
| E0115 | 非法多点前缀（如 `...P`，应使用 `..P` 或 `../../P`） |
| E0130 | 载荷内出现挂载 |
| E0131 | `#[!ref]` 带 payload |
| E0132 | 非法元信息写法或使用预留的 `@` |
| E0133 | 挂载没有合法宿主，或试图挂在纯标量/裸引用上 |
| E0135 | 非引用分类 decorator 出现在 trailing 位置 |
| E0136 | 逗号后不是同类 peer 或悬空逗号 |
| E0201 | `#[!ref]` 未定义 |
| E0305 | `#[Type]` 的分类 Type 未声明 |
| E0306 | 同类型 decorator 合并冲突 |
| E0307 | Type `base` 环 |
| E0202 | 根成员、对象成员或元信息声明重名 |
| E0401 | 元信息引用成环或嵌套过深 |

历史版本的挂载写法不再接受。

---

## 10. 模型与 VSLB

- 模型仍是 `Entry / Container / Mount`；没有新的 Container kind。
- 前置元信息组按顺序映射为宿主的 Mount：
  - inline 分类：`is_ref = false`，`type = Type ref`，`payload = value`；
  - 引用：`is_ref = true`，`ref = 元信息符号`，无 payload。
- annotation payload 是普通 `role=bag` / object 数据；纯数据，不含 Mount。
- `quoted` 标记进入 Name；VSLB 的字符串表不区分，解码后由 Name 标记还原；
  printer 用 `quoted` 决定是否加反引号。
- 分隔符（`,`/`;`/NEWLINE）不进入 VSLB；printer canonical 用逗号/换行。
- 顶层 `!` 声明按声明顺序独立保存，不混入普通根条目；见 [VSLB 线格式](wire-format.md)。

---

## 11. 示例

### 11.1 quoted ident

```vsl
package /demo/quoted

#[Doc{ text = "带点的名字" }]
`A.B` { child : Text = "x" }

Selected = `A.B`.child
```

- `` `A.B` `` 是一个 segment；`.child` 是它的子成员。
- `#[Doc]` 包裹 `` `A.B` ``，不包裹 `child`。

### 11.2 内联项与引用

```vsl
package /demo/decorators

#[Doc{ text = "生命值" }, Range{ min = 0, max = 999 }, !theme, !layout]
Health : Int = 100

#[Doc{ text = "面板" }, !uiTheme]
Panel : Widget {
    #[Doc{ text = "标题" }]
    Title : Text = "Settings"
}

!theme = [Theme{ color = "#FF8800" }]
!layout = [{ gap = 8 }]
!uiTheme = [!theme, !layout]
```

### 11.3 类型与定义

```vsl
Doc : Type {
    fields = [
        { name = "text", type = Text }
        { name = "i18n", type = I18n }
    ]
}

Theme : Type {
    base = [Doc]
    fields = [ { name = "color", type = Color } ]
}

!theme = [Theme{ text = "主题", color = "#FF8800" }]
!layout = [{ gap = 8 }]
```

### 11.4 没有 meta 内 meta

```vsl
#[Doc{
    text = "HP"
    i18n = { lang = "zh" }
    note = { level = 2 }
}]
Health : Int = 100
```

### 11.5 分隔符

```vsl
A : Int = 1, B : Int = 2; C : Int = 3

#[Doc{ text = "D" }, Range{ min = 0 }]
#[!theme]
D : Int = 4

#[!layout, !theme] Panel { }; Next : Int = 2

!layout = [{ gap = 8 }]
!theme = [Theme{ color = "#3366FF" }]
```

---

## 12. 迁移

参见[元信息迁移表](metadata.md#从旧文本迁移)。有序重复调用、裸返回和匿名数据项迁至列表；按原始节点在完整序列中的位置重写使用方，不要按同名项计数。比如 `[Print {}, Wait {}, Print {}]` 中第二个 `Print` 是 `#2`，不是 `#1`。重复成员若本意是配置覆盖，应改成独立组合层或由作者明确保留一个定义。

---

## 13. 一致性等级

v0.7 沿用 v0.3 的 C0–C5：

- C0：可解析 + 诊断；
- C1：结构模型 + 规范文本；
- C1W：VSLB 模型相等 + 确定性字节；
- C2：地址/作用域/引用解析；
- C3：Profile 类型/字段校验；
- C4：规则/展开；
- C5：Host/工具链。

v0.7 的 C1 必须额外满足：

1. quoted ident 的 `quoted` 标记往返；
2. 前置元信息分组归属往返；
3. 逗号/semicolon/newline 的 entry 分组可规范化；
4. annotation payload 内无 Mount；
5. 独立元信息声明、引用位置及各项顺序在 VSLB 编解码后保持不变。

---

## 14. 开放项

1. 同类型 decorator 的 merge 细节（字段级/标量冲突）由 Type 的 `merge` 定义。
2. 稳定身份与跨版本追踪由上层机制提供，不改变列表的当前位置寻址。
3. prefix decorator 的 `;` 是否保留为“分组”语义，还是只作为 trivia。
4. 分类名的命名空间拼写（引号名 vs Profile 别名）。
5. `quoted` 是否允许 canonical 去引号（当前保留，避免 `A.B`/`` `A.B` `` 互改）。
