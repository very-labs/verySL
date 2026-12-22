# 节点规则注册与引脚预览

`GraphNodeRegistry` 按完整类路径查找规则。通过 `load_directory` 注册内置目录，或通过 `load_profiles` 一次提交多个带来源名的 `GraphNodeProfile`。后者的文本和来源只需在调用期间有效。每批规则共同生效，任意错误会撤销整批。重复类会报告两处来源和条目名称。目录按文件名排序，来源采用文件名，若不同目录含同名文件，可用带命名空间的来源名提交文本。

## 成员与引脚

节点成员沿用 VSL 原有类型声明、继承与覆写。`UEGraphNodeSchema` 单独描述图上的引脚和预览行为。`Base` 以完整类路径引用已注册或同批声明的父规则，允许跨文件、多级单继承。缺失父规则和继承环会使整批加载失败。Bootstrap 的父类统计不自动启用引脚继承。

```vsl
Check : UEGraphNodeSchema {
    Class = /Script/Example.Check
    ExecPattern = .Branch
    Pins = [
        { Name = "Condition", Direction = .In, Type = bool, Default = true }
        { Name = "then", Direction = .Out, Type = exec }
    ]
}
StrictCheck : UEGraphNodeSchema {
    Class = /Script/Example.StrictCheck
    Base = /Script/Example.Check
    Title = "Strict Check"
    OverridePins = [{ Name = "Condition", Direction = .In, Default = false }]
}
```

子规则保留自己的 `Class` 和来源。省略 `Title` 或 `ExecPattern` 时继承父规则对应行为，显式指定时优先于展开计算的结果。提供 `Pins`、`Expand` 或 `Handler` 会整体替换父规则的引脚生成方式。

`OverridePins` 仅用于继承的引脚，按名称和方向匹配，逐项覆写 `Type`、`Default` 或两者。更换类型会清除原类型的附加信息和默认值。固定引脚在加载时验证，动态引脚在展开后验证，目标缺失时报告错误。真实资产引脚优先，覆写不修改资产实例。

`Macros` 以 `Blueprint` 完整对象路径和 `Graph` 引用共同选择一组 `Pins`。子类可继承整组宏，不能对不同宏共用 `OverridePins`。例如预览标准循环时传 `--pins /Script/BlueprintGraph.K2Node_MacroInstance --macro /Engine/EditorBlueprintResources/StandardMacros.StandardMacros:ForEachLoop`。实例成功解码出零个引脚时仍保留空列表。

`Title` 可由多段文字和字段引用组成。容器引脚用 `Container = .Array`、`.Set` 或 `.Map` 声明，映射额外指定 `ValueType`。引用传递用 `Passing = .Ref` 或 `.ConstRef`。这些规则只影响图预览。

## 用 VSL 声明引脚

固定引脚直接列在 `Pins` 中。需要按数量生成引脚时，在目标位置插入一个 `Repeat` 组。以下规则可直接放进节点目录，重新加载即可生效。

```vsl
Group : UEGraphNodeSchema {
    Class = /Script/Example.Group
    ExecPattern = .Pure
    Pins = [
        { Repeat = .InputCount, Min = 1, Max = 8, Pins = [
            { Name = { Prefix = "Item", Value = Index }, Direction = .In, Type = int, Default = 7 }
        ] }
        { Name = "Result", Direction = .Out, Type = int }
    ]
}
```

`--pins /Script/Example.Group --inputs 2` 依次得到 `Item0`、`Item1`、`Result`。`InputCount` 和 `OutputCount` 分别取 `--inputs` 和 `--outputs`，也可以直接传入 C++ 上下文。组按 `[First, Count)` 逐次生成，每次保留组内声明顺序。`First` 默认为 0，计数包含已在组外列出的前 `First` 项。

动态名称对象的 `Value` 引用 `Index` 或 `Letter`，分别从 0 或 A 起算。`Prefix`、`Suffix` 是可选文本。注册时检查 `0 ≤ First ≤ Min ≤ Max ≤ 4096`、`First < Max`、字母上限 26 和同方向重名。每条规则最多一个重复组，最多生成 8192 个动态引脚。`Repeat` 与 `Handler` 互斥。自定义规则可按 [flow.vsl](../profiles/built-in/nodes/blueprint/flow.vsl) 迁移。

## 按类型绑定动态展开

`Class` 必须是 VSL 绝对引用，可指向 K2 或其他图节点类型。`ExecPattern` 和 `Direction` 使用点号枚举写法。`Type` 使用类型引用，`int` 和 `bool` 的固定默认值分别写作整数和布尔值。`Expand` 引用同一注册表中唯一的 `UEGraphExpansion`，允许跨文件前向引用。多个类型可以共享展开定义。`Expand` 与节点自身的 `Pins`、`Handler` 互斥。

```vsl
Choice : UEGraphNodeSchema {
    Class = /Script/Example.MaterialChoice
    ExecPattern = .Pure
    Expand = Options
}
Options : UEGraphExpansion {
    Source = Arguments
    Require = Resolved
    Pins = [
        { ForEach = .Rows, Name = { Prefix = "Is", Value = Row.Name }, Direction = .Out, Type = bool }
    ]
}
```

传入 `--arg Visible --arg Enabled` 得到 `IsVisible` 和 `IsEnabled`。适配器将数据行放入 R2 规则独立的 `pin_rows`，将引脚声明编译为 `derive_port`。核心负责遍历、方向过滤和名称拼接。适配器根据发射序号和来源行恢复 UE 类型、容器、引用和默认值。展开不读写节点成员表。每次预览在过滤前最多处理 8192 项。这里仅计算引脚，不执行 R3 子图替换。

`Source` 引用 `Function`、`Variable`、`InputAction` 或 `Arguments`。`Require` 要求标志存在，`Reject` 要求标志不存在。`When = Pure` 检查标志，`When = { Not = Pure }` 取反。`ForEach` 支持 `.Rows`、`.Inputs` 和 `.Outputs`。`Row.Name` 取字段名，`Row.Direction` 保留来源方向，`Row.Type` 保留完整类型，`Row.Default` 只应用于输入。`Title = Label` 使用数据源标签，`Title = { Append = Label, Separator = " " }` 在原标题后追加标签。`PatternIf` 成立时采用 `Pattern`。详见[内置展开](../profiles/built-in/nodes/blueprint/expansions.vsl)。

旧规则中的字符串引用和表达式需要迁移。名称和文本默认值中的字符串按字面保留，加载器不会对其进行插值或二次求值。

新增查询能力优先使用 `register_source`，在加载规则前注册。回调仅返回标签、标志和有序字段。`register_expander` 和 `register_handler` 保留给需要直接生成结果的外部扩展。旧的 `ue.k2.function`、`ue.k2.event`、`ue.k2.variable`、`ue.k2.input_action` 绑定需迁移到内置展开。`rule_source`、`expansion_source` 和 `data_source` 分别标识类型规则、展开定义和数据源。

## 数量上下文

```cpp
GraphNodeContext context;
context.output_count = 3;
auto preview = rules.resolve(node, nullptr, context);
```

| 节点 | 显式总数 | 预览顺序 |
|---|---|---|
| ExecutionSequence | `output_count` 2 至 4096 | `execute`，`then_0` 至 `then_N` |
| MultiGate | `output_count` 2 至 32 | `execute`，`Out 0` 至 `Out N`，`Reset`、`IsRandom`、`Loop`、`StartIndex`，末项默认值为 `-1` |
| DoOnceMultiInput | `input_count` 1 至 25，不含 Reset | A 输入输出对、Reset 对、其余字母对，每对依次为 `In` 和 `Out` |

输出末尾编号 N 为总数减一。4096 是离线预览的分配上限。MultiGate 受 32 位门状态限制。UE 5.8 对字母索引检查为小于 `Z - A`，因此只展开 A 到 Y。未给数量或超界时保留节点规则和诊断，引脚为空。初始模板的默认数量不能证明实例数量。

`rule_source` 记录来源和条目，`handler` 记录处理器。`pin_source` 区分实例、规则、处理器、固定 Bootstrap 模板或无可用引脚。实例引脚存在时保留原顺序、ID 和连线。预览只用于展示，不能将其写入真实资产或用来推断连接。自定义处理器也应遵守此约束。
