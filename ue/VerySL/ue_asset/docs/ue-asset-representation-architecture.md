# UE 资产正文与继承

`vsl-ue export` 默认写对象，不先列包表。读一条声明时，冒号左边是 UE 原名，右边是它直接继承的类、实例化的类型，或作为起点的对象。花括号里是本对象实际保存的字段和子对象。

## 引入和版本比较

`asset` 和 `resolved` 只为实际使用短名的外部包写 `using`，每包一次。`using` 按完整包路径、最外层对象按 UE 原始对象名升序排列。两者都在加反引号前按 UTF-8 字节比较，区分大小写，不受当前语言环境或原包表顺序影响。字段、子对象、数组、引脚和连线不参与这次排序。增删一个无关对象不会重排其他对象。见[顺序和差量测试](../tests/test_asset_imports.cpp)。

同名不按 `using` 顺序猜。两个包都提供 `Icon` 时分别写 `/Game/A/Icon.Icon` 和 `/Game/B/Icon.Icon`；局部声明遮蔽外部类型时写 `WidgetTree : /Script/UMG.WidgetTree`。即使没有看到同名对象，若从正文不能唯一还原某个外部引用的归属，也保留全名。子路径保留对象层级，字符串里的路径不改。底层 `Import`、`Export` 和索引仍按原包保存，`using` 不替代这些记录。

## 类、实例和原型

下面摘自同一份蓝图的不同对象，省略无关字段：

```vsl
package /Game/Example/BP_Example
using /Script/Engine

BP_Example : Blueprint {
    ParentClass = Actor
    GeneratedClass = BP_Example_C
}
#[{ MetaClass = BlueprintGeneratedClass }]
BP_Example_C : Actor {
    ClassDefaultObject = Default__BP_Example_C
    ClassGeneratedBy = BP_Example
    ExampleCount : int32
}
Default__BP_Example_C : BP_Example_C {
    ExampleCount = 42
}
```

`BP_Example` 是蓝图资产。真正继承 `Actor` 的是生成类 `BP_Example_C`。`MetaClass` 说明这个类对象本身的 UE 类型是 `BlueprintGeneratedClass`，而不是说它继承自 `BlueprintGeneratedClass`。`Default__BP_Example_C` 是该类的默认对象（CDO），`42` 是它实际保存的值，不是字段声明的一部分。

引用同包对象也用冒号。例如，假设包里有下面两个实例：

```vsl
Desk : BP_Example_C { ExampleCount = 7 }
OtherDesk : Desk { }
```

`OtherDesk` 和 `Desk` 同包同类，能从 `Desk` 得到类型和 `7`，不必再写一次。原型在外部包，或两者的类不同时，冒号右边的对象不足以确定当前实例的类型。例如 `M_Example` 是父材质，`MaterialInstanceConstant` 才是子对象的类：

```vsl
package /Game/Example/MI_Example
using /Game/Example/M_Example
using /Script/CoreUObject
using /Script/Engine

#[{ Class = MaterialInstanceConstant }]
MI_Example : M_Example {
    SurfaceRoughness : float = 0.75
    SurfaceColor : LinearColor = { R = 1.0, G = 0.5, B = 0.0, A = 1.0 }
}
```

- `Class` 和 `MetaClass` 只在对象的匿名元信息 `#[{ … }]` 中表示类型，二者不能同时出现。引用与声明头共用作用域和 `using`。正文里的同名 UE 属性仍是普通字段。一个包里的对象可以各有自己的类型。
- 类声明有父类时用冒号写父类，并用 `MetaClass` 记录类对象的类型。普通对象有模板时以模板为原型，否则直接写类型。CDO 仍写所属类，另有模板时用 `Template` 指明。
- 材质实例、材质函数实例、黑板的 `Parent` 表达继承，优先放在冒号右侧。另有 UE 模板时同时保留 `Template`。控件槽位的 `Parent` 只是指向面板的引用，不是父类。
- 内部分类按完整类路径、同包父类以及可用的反射和重定向匹配，见[分类实现](../src/graph/asset_kind.cpp)。没有匹配的对象仍使用实际类型、字段和子对象，不添加分类标签。

### 需要计算继承值时

默认导出回答“这个对象保存了什么”。要看“它从父对象取得了什么”，使用只读导出：

```sh
vsl-ue export "$UE_ASSET" --view resolved --mount /Game=Content
```

例如父样式保存了字体和灰色，子样式只保存红色。默认正文里子样式仍只有红色；能查到父包时，只读结果里还有父样式的字体。没有父包时保留原引用并提示，不把未知值写成零。这里不运行构造脚本，也不推测引擎或项目配置提供的默认值。

不挂载目录就只查本包。可以多次指定 `--mount`，每个虚拟根只对应一个内容目录；按引用读取所需的 `.uasset`，不扫描目录，不跟随指向其他位置的链接。依赖最多 128 个包、合计 128 MiB。文件在挂载目录内时按相对路径确定包名，也可用 `--pkg /Game/Example/Child` 显式指定。只读结果没有 `UEAssetSource`，不能拿来重建。

`ClassDefaultObject` 在声明它的类中确定，不能到使用它的实例里重新按短名查找。若实例附近有同名对象，内部分析改用 `./D` 等包根路径。显式模板优先于类默认对象；默认对象没有显式模板时再找父类的默认对象。循环会被拒绝。继承只带入已保存的值，不复制所属关系、子对象、函数局部量或连线。普通数组整项覆盖。

[C++ 接口](../include/vsl/ext/ue_asset/package.hpp)有两个不同用途：

- `resolve_asset(source, dependencies, result, error)` 接收已有的正文模型和依赖模型指针。`result.model` 是只读结果，`result.inherited_from` 把继承字段的完整路径映射到实际提供值的字段，例如 `/Game/Room.OtherDesk.ExampleCount` 对应 `/Game/Room.Desk.ExampleCount`。合并的列表用 `.#0` 等从零开始的位置定位。`result.diagnostics` 提示缺失或冲突；失败时不替换原结果。见[取值与来源测试](../tests/test_asset_values.cpp)。
- `lower_asset_inheritance(source, lowered, error)` 用于本包类型索引和语义分析，外部引用不展开。`base` 只出现在内部转换结果中。两种操作都不改动原正文，普通解析和打印不计算继承。见[作用域与覆盖测试](../tests/test_asset_view.cpp)。

## 对象、引用和连线

- 同包 `Outer` 直接表示为嵌套，引用使用 `WBP_Example.WidgetTree.Panel` 这样的对象路径。若同名属性恰好指向同名子对象，只写一次子对象。不同所有者下的同名控件各自保留。嵌套对象与包根的类重名时，用 `Room_C : ./Room_C` 明确引用包根，不改原名。
- 蓝图、动画蓝图、控件蓝图及可解码的 Niagara 图保留节点、引脚类型和默认值。只有两端都能确认的连线才写 `->`，一对多时右侧为目标列表。材质与材质函数使用 `<-` 指明输入来源；不能确认输出通道或常量优先级时保留原字段。
- `Exec` 和 `exec` 表示同一种执行引脚，保留原拼写。动画状态机的入口可直连状态的 `Transition` 输入，这不代表普通执行引脚能连数据引脚。Niagara 两端都重复记录的连线按原顺序列出并提示；只有一端多出的记录不补成连线。
- 引入 `/Script/Engine` 后，数据表的 `Rows` 中每一行可写成 `Pair : MirrorTableRow { ... }`，字符串表按原键列出源文和备注。材质参数只在名称、层级和附加字段不会产生歧义时展开。复杂参数仍按原记录显示。
- 函数按已解码的角色写成 `EntryPoint : int32 { Role = .Parameter }`，也区分 `.OutParameter`、`.Return` 和 `.Local`。重写目标用 `SuperStruct` 表示，属于函数依赖，不加入类或结构体的父链。角色未保存时不猜。
- 对能确认的 `RichCurve`，浮点曲线用 `Value`，向量按保存的静态下标写 `X/Y/Z`，颜色写 `R/G/B/A`。只保存下标 2 的向量仍写 `Z`。关键帧顺序、切线和原属性绑定不变。未知属性可保留 `字段 : 类型` 而不写虚构的值。

不同图中的连线摘录：

```vsl
K2Node_CustomEvent_0.Outputs.then -> K2Node_CallFunction_0.Inputs.execute
AnimStateEntryNode_0.Outputs.Entry -> AnimStateNode_1.Inputs.In
BaseColor <- M_Example.MaterialExpressionVectorParameter_0.RGB
Roughness <- M_Example.MaterialExpressionScalarParameter_0
```

### 只读结果中的关联

- 材质参数按种类、名称、关联范围和层下标匹配。全局简写和同一个全局参数原记录互相覆盖，不覆盖同名分层参数。父材质或材质函数只提供表达式集合中能确认归属、名称和已保存默认值的标量或向量。黑板按键名和键类型合并，冲突时保留本地记录并提示。
- 结构体的变量名、标识、显示名及枚举项能唯一对应时，表行才展示 `Effect = Close`、`` `RangeMax (8bit)` = 19 ``。未保存 `Effect` 的行仍不补值。结构体可直接显示可确认的字段及默认值，详细描述仍保留。缺少证据时保留原字段和原值。
- 组件模板与挂接、各控件树的槽位与内容、行为树的子节点分别核对，嵌套和原始顺序不变。Niagara 仅在版本、来源和图唯一对应时显示选中版本的 `Source` 或 `GraphSource`，保留其他版本。`ParentAtLastMerge` 不作原型。未读到引脚时会提示，不能据此断言没有连接。
- 序列只在绑定标识一一对应时并列展示 `Spawnable` 或 `Possessable` 与轨道，两种时间单位各自保留。蒙太奇只在区间明确且 `AnimTrack` 没有其他字段时直接列 `AnimSegments`，重复引用不去重。缺少骨名和父索引时不推测骨骼层级。

## 导出、改值和重建

```sh
tool=build/extensions/ue_asset/vsl-ue
mkdir -p build/offline
"$tool" export "$UE_ASSET" --out build/offline/original.vsl
cp build/offline/original.vsl build/offline/changed.vsl
# 修改 changed.vsl 中已有且可写的值，再执行：
"$tool" rebuild build/offline/changed.vsl --base "$UE_ASSET" --out build/offline/candidate.uasset
```

地图用 `.umap` 输出，也可导出二进制 `.vslb`。若使用 `--pkg`、`--bootstrap` 或自定义布局，导出和重建时保持一致。`patch` 默认按资产正文应用差量；字段或原片差量须与导出时显式指定同一个 `--view fields` 或 `--view raw`。详见[完整命令](../README.md#editing-an-existing-package)。

包头的 `UEAssetSource` 只记录原包全部字节的 `SourceBlake3`。正文不嵌入未知字节、缓存或包表，不能独立替代原件。无修改时直接返回原字节；有修改时从同一原包重新定位字段，按原布局编码并复读候选包。复读结果必须与请求的模型一致，否则拒绝输出。

改值时保留类型元信息、`using` 和对象顺序。对象身份、类继承和连线不能通过改值替换；已有引用与容器的修改按[逐路径规则](offline-path-writes.md)校验。不再把正文中的 `class` 或 `metaclass` 当作类型标记，也不回退到旧的全路径或对象顺序。请从原包重新导出基线、应用改动并生成新差量。真实同名属性仍按其 UE 声明读写。

`--view package` 查看原包表与版本；`--view fields` 查看底层属性和原生字段；`--view diagnostic` 用于检查字节和解码错误。C++ 宿主可用 `SerializationContext` 按原导出表索引保留原始字节和诊断。各视图的写入权限见[读写说明](ue-asset-bridge.md#序列化上下文与诊断)。

## 验证往返

在启用 UE 扩展和测试的构建中，使用与引擎匹配的反射快照，按目录检查 `.uasset` 和 `.umap`，不改动原包：

```sh
cmake --build build --config Release --target test_offline_corpus
build/extensions/ue_asset/test_offline_corpus "$UE_BOOTSTRAP" --asset-view --all \
  "$UE_ENGINE/Content" "$UE_ENGINE/Plugins"
```

`--asset-view` 使用与命令行相同的结构化引脚默认值，检查正文和只读继承结果。`--all` 另查包表、字段和原始视图，并纳入超过 1 MiB 或 2,000 个导出的包；省略时这些大包计入 `skipped_large`。没有导出对象的合法包仍有包声明，正文保留来源摘要，不添加占位对象。

五种视图都检查文本打印后重新解析、再次打印一致，以及 VSLB 只读校验、解码、结构与哈希核对、重新编码字节一致。各计数按包统计：

| 视图 | 通过条件 |
|---|---|
| `asset` | `text_ok`、`binary_ok` 分别表示用正文文本和 VSLB 配合同一原包重建，逐字节相同。`view_ok` 还要求继承分析及只读结果通过。 |
| `resolved` | `resolved_ok` 要求短名与全路径得到相同的值、来源和诊断；两种输入均不能写回，也不改变已有输出。未挂载的外部依赖等提示单列。 |
| `package` | `package_ok` 要求文本和二进制的包表都不能写回，已有输出不变。 |
| `fields`、`raw` | `fields_ok`、`raw_ok` 分别要求从文本和二进制重建的整包都与原包逐字节相同。 |

通用解码默认最多校验 400 万个节点。离线命令行读取大型二进制模型和物理视图写回使用 800 万节点上限；C++ 调用方可用 `wire::decode(bytes, {.max_nodes = ValidateLimits::offline_max_nodes})` 读取这些模型。正文写回仍为 400 万节点，写回深度上限均为 256。

无修改时的字节一致不代表任意字段都能改写。[正文改值测试](../../tools/tests/test_editor_apply.py)另行比较文本、二进制和差量的写回结果，重新导出后改回原值并比较整包字节。原生字段改值和 UE 重存后的复读见[离线验证](offline-coverage.md#复跑)。
