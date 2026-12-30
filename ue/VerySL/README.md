# UE 集成

## 目录结构

| 目录 / 文件 | 职责 | UE 是否编译 |
|---|---|---|
| `VerySL.uplugin` / `Source/VerySLEditor/` | UE 编辑器插件与 Commandlet | 是 |
| `tools/hooks/` | UBT `PostBuildSteps` 调用的构建钩子 | 否（构建后按需调用） |
| `tools/scripts/` | Bootstrap 导出、打包与校验，编辑器资产暂存、核验和发布 | 否 |
| `tools/cli/` | 离线命令行工具 `vsl-ue`（CMake 构建） | 否 |
| `tools/tests/` | CLI 与脚本测试，可选的隔离工程 UE 端到端测试 | 否 |
| `ue_asset/` | 引擎无关的 UE 资产离线解析/改写 C++ 库（[README](ue_asset/README.md)） | 否 |

- 将当前 `VerySL` 目录放到工程的 `Plugins/` 下，由 Unreal Build Tool 构建编辑器插件。

## 用 verySL 改写资产

有原包时，用 `apply-offline` 直接生成新的 `.uasset`，无需运行 UE。下面的[示例计划](ue_asset/examples/string-table/edit.vsl)修改已有 `/Game/Example/ST_Example` 字符串表，要求存在 `Leave` 键且布局支持备注，输出必须尚不存在。

```sh
tool=build/extensions/ue_asset/vsl-ue
mkdir -p build/asset-demo
"$tool" apply-offline ue/VerySL/ue_asset/examples/string-table/edit.vsl \
  --base "$GAME_CONTENT/Example/ST_Example.uasset" --out build/asset-demo/edited.uasset
```

[完整操作与验收](ue_asset/docs/asset-plans.md)包括如何用编辑器创建基线、从[归档](ue_asset/docs/baseline.md)直接修改、只读重载候选包，以及蓝图、控件、材质和表格的写入范围。要描述自定义序列化，先用 [CodecAtom](ue_asset/docs/codec-atoms.md) 组合布局，再用 [NativeSet](ue_asset/examples/string-table/native.vsl) 按路径改写已授权的字段。离线改写不生成蓝图字节码或着色器。

## 项目依赖查询

构建 `vsl-ue` 后，用 `deps` 指定一组挂载根。每个根对应一个 Content 目录，插件使用自身挂载名。查询使用区分大小写的完整包路径或对象路径。

```sh
tool=build/extensions/ue_asset/vsl-ue
"$tool" deps /Game/Example/BP_Item --mount "/Game=$GAME_CONTENT" --mount "/Engine=$UE_CONTENT" --mount "/ExamplePlugin=$PLUGIN_CONTENT"
"$tool" deps /Engine/EngineMaterials/WorldGridMaterial --mount "/Engine=$UE_CONTENT" --mount "/Game=$GAME_CONTENT" --reverse --closure
"$tool" deps /Game/Example/BP_Item --mount "/Game=$GAME_CONTENT" --cycles
"$tool" deps /Game/Example/BP_Item.BP_Item_C --mount "/Game=$GAME_CONTENT" --bootstrap "$BUNDLE" --is-a /Script/Engine.Actor
```

默认 TSV 按引用列出来源、种类、字段、原始目标、状态和重定向后的路径。`--reverse` 查直接引用者，允许目标尚未挂载。对象查询只匹配精确对象，包级导入和软路径表留在包上。`--closure` 按包遍历，去重并排除起点。`--cycles` 返回与起点互相可达的跨包循环成员，包含起点，无循环时为空。遍历保留未解析的叶节点和中间重定向包。`--is-a` 沿 SuperIndex 和可选的原生反射链查询，返回 `yes`、`no` 或 `unknown`。缺失父类、无证据的根和循环会使查询提前终止。

`--is-a` 要求起点能从索引或反射快照中找到。两个相同的缺失路径返回 `unknown`。已知类型的 `SuperIndex` 可直接证明它继承了指定的外部父类。原生类型按重定向后的路径比较。

诊断输出列出挂载范围、包数、对象数、引用记录数、未读属性块数和重定向解码数。`external` 表示挂载范围以外，`missing-package` 与 `missing-object` 区分根内缺包和包内缺对象。`invalid` 表示引用无效或重定向无法解码，`cycle` 表示重定向循环。导入表可能包含未使用项，引用统计包含同包边和不同来源指向同一目标的记录。详见[索引范围与更新](ue_asset/docs/ue-asset-bridge.md#项目索引与更新)。

## 蓝图跨包成员查询

```sh
"$tool" graph "$GAME_CONTENT/Example/BP_Item.uasset" --functions \
  --mount "/Game=$GAME_CONTENT" --mount "/ExamplePlugin=$PLUGIN_CONTENT" \
  --bootstrap "$BUNDLE" --out build/item.vsl
```

默认只读事件页。`--functions` 额外读取 `FunctionGraphs`，以 `GraphKind = .Function` 标记函数图。`--mount` 开启成员查询，输入资产必须位于唯一的挂载根下。`--bootstrap` 可选，提供原生类和成员重定向信息。

原始引用保留在 `Function`、`Owner`、`Variable` 和 `VariableOwner`。`FunctionBinding` 与 `VariableBinding` 记录查询状态、类路径和成员名。`Blueprint` 和 `Native` 表示已找到声明。`Local` 标记局部作用域。`External`、`MissingPackage`、`MissingObject`、`Cycle`、`Invalid` 和 `Unknown` 表示查询未完成，此时路径只说明查询停在哪里。

挂载模式从同一次包读取中提取输入图和索引记录。局部作用域优先，其次是自身上下文，最后使用显式 `MemberParent`。无 Outer 的导入项按 `PackageName` 定位。普通成员缺少上下文和所有者时返回 `Unknown`。函数入口还可通过同名函数图及本类导出确认。

查询沿生成类父链查找函数导出、`NewVariables` 和当前构造脚本 `AllNodes` 中的组件。变量表损坏或当前脚本的节点集合无法确认时，仍可返回已确认的本类声明。其余变量查询停在该类并返回 `Incomplete`。当前按名称匹配，未按 GUID 追踪改名，未展开宏、接口分派或局部作用域。声明位置不保证运行时调用目标。

## 蓝图调用、变量读写与路径查询

`bp` 同时读取事件页和函数图。下例先列出指定包的使用点，再按声明类和成员名查整个挂载范围。可重复传 `--mount`，原生声明查询需提供 `--bootstrap`。

```sh
pkg=/Game/Example/BP_Item
cls="$pkg.BP_Item_C"
"$tool" bp uses "$pkg" --mount "/Game=$GAME_CONTENT"
"$tool" bp callers "$cls" Refresh --mount "/Game=$GAME_CONTENT" --mount "/Feature=$PLUGIN_CONTENT"
"$tool" bp reads "$cls" Count --mount "/Game=$GAME_CONTENT"
"$tool" bp writes "$cls" Count --mount "/Game=$GAME_CONTENT"
```

`uses` 的 TSV 保留原始引用、绑定状态、声明和来源。`graph_id` 与 `node_id` 是包内从 1 开始的导出索引，资产重新保存后可能变化。`callers`、`reads`、`writes` 只匹配 `Blueprint` 或 `Native` 的完整声明类路径和成员名。继承成员归入声明类。局部变量、未解析引用不会出现在反向结果里。发现解码错误时，标准错误会提示结果不完整。

用实际包中的节点编号替换下例数字。`exec` 沿执行线，`data` 沿数据线。`--reverse` 从目标向来源遍历，输出仍按原连线方向列出节点编号和引脚名。

```sh
"$tool" bp exec "$pkg" 12 --to 36 --mount "/Game=$GAME_CONTENT"
"$tool" bp data "$pkg" 36 --reverse --mount "/Game=$GAME_CONTENT"
```

默认列出从起点可达的全部同类连线，保留平行分支和回边。`--to` 只列一条按连线数最短的路径，同长时按原连线顺序选择，目标不可达时返回失败。遍历限制在单张图内，按节点连接推导可达性，不判断分支条件或节点内部各引脚间的值依赖。

当前识别标准 `K2Node_CallFunction`、`K2Node_CallParentFunction`、`K2Node_VariableGet` 和 `K2Node_VariableSet` 的完整类路径。入口节点不算调用。查询不展开宏、自定义派生节点、动态分派或跨函数执行路径。

### 跨函数调用链和输入来源

```sh
"$tool" bp chain "$cls" Refresh --mount "/Game=$GAME_CONTENT"
"$tool" bp chain "$cls" Refresh --reverse --mount "/Game=$GAME_CONTENT"
"$tool" bp origins "$pkg" 36 Condition --mount "/Game=$GAME_CONTENT"
```

`chain` 按生成类完整路径和函数图名定位函数体。正向查询保留每个静态调用点，只对绑定到蓝图声明的目标继续展开。反向查询沿已确认的声明回查，支持从原生声明开始。事件页可作为调用来源，遇到事件页即停止向上追踪。`depth` 从直接调用的 1 开始，表示最少调用层数。每个函数体只展开一次，保留重复调用点和递归边。结果包含未接执行线的调用点，不表示实际执行顺序。

`origins` 从指定节点的唯一数据输入引脚开始。使用 `data --reverse` 输出的 `input` 列原名。每行的 `parent` 指向上一步的 `id`，根行为 0。查询沿连线和转接点回溯，遇到可解析的蓝图调用时，按输出名进入各个匹配的返回节点。若追到函数入口参数，则回到本次调用的同名实参。它不把其他调用点的实参混入当前路径。

`variable` 表示查到变量读取，`source` 表示普通节点输出，`unconnected` 表示未找到有效输入连线。查询不会猜测最近一次变量写入、默认值或原生函数内部计算。未匹配或重名的引脚、无可用函数体、递归和连线循环都会停止当前分支。查询对结果行和待处理分支合计设置了 16,384 项的上限，超限时返回错误。

### 变量读取前可能生效的写入

从 `bp uses` 选择已解析的自身成员读取节点，使用包内节点导出编号查询。对于有赋值输入的结果行，可将 `source` 和 `input` 传给 `origins` 继续回溯。

```sh
"$tool" bp reaching "$pkg" 24 --mount "/Game=$GAME_CONTENT"
"$tool" bp origins "$pkg" 18 Count --mount "/Game=$GAME_CONTENT"
```

普通读取沿数据线找到每个分支上第一个带执行引脚的使用节点 `consumer`。带执行引脚的读取直接在该节点求值。查询从使用节点执行前向上游搜索，遇到同一声明的自身写入即停止该分支。循环可使赋值节点读到上一轮自身的写入。每个使用节点和来源组合只保留一条从入口经过来源到使用节点的执行路径 `exec_path`，分支输出名随路径显示。`values` 列出直接连到赋值输入的节点和输出引脚，空列不推断具体值。

| kind | 含义 |
|---|---|
| `write` | 该路径上最后一个明确写入自身成员的节点 |
| `entry` | 存在从入口到使用位置且没有明确自身写入的路径，值可能来自图外 |
| `possible-alias` | 写入相同声明但接收对象不确定，同时保留更早的来源 |
| `unreachable` | 从已识别的入口沿执行线无法到达，来源编号为 0 |

分析限于单图的显式连线，入口识别标准函数入口、事件和自定义事件。仅接受已绑定到蓝图或原生声明且未指定其他接收对象的自身读取。纯节点按节点级依赖传播，不区分其内部各输出的计算。查询不求解条件真假，也不模拟函数副作用、宏、顺序节点各输出间的隐式执行顺序或跨帧状态。结果代表静态候选，不能保证运行时一定采用某个值。

### 跨函数写入与影响范围

`effects` 从一个函数或事件入口出发，列出执行线上可达的成员写入、每个自身读取在使用位置可能读到的来源，以及无法继续分析的调用。`impact` 从一次已绑定的自身写入出发，只列出该写入可能供值的读取。两者都会扫描全部挂载包。

```sh
"$tool" bp effects "$pkg" 12 --mount "/Game=$GAME_CONTENT"
"$tool" bp impact "$pkg" 18 --mount "/Game=$GAME_CONTENT"
"$tool" bp impact "$callee" 18 --entry "$pkg" 12 --mount "/Game=$GAME_CONTENT"
```

默认从写入所在图的各个入口分别查询。要找被调函数返回后对调用者的影响，使用 `--entry` 指定外层入口的包和节点编号。`entry` 列保留本次分析的根入口。`calls` 和 `source_calls` 分别按从外到内的顺序列出读取侧和写入侧的调用点。相同函数的不同调用点独立返回，循环中同一调用点合并各轮来源。

| kind | 解释 |
|---|---|
| `write` / `possible-alias` | 已绑定的自身写入或接收对象不确定的写入 |
| `read` / `alias-read` | 读取可能来自 `source_package` 和 `source` 指定的自身写入或潜在别名写入 |
| `entry` | 读取可能沿用根入口的值 |
| `opaque-call` / `recursive-call` | 未展开的调用或递归边，沿用调用前的已知来源 |

读取行的 `node` 是读取节点，`consumer` 是第一个执行使用位置。`data_path` 给出一条经过纯计算节点到达该位置的路径。一次读取可能供多个位置使用，输出行数因此可能大于读取节点数。`impact` 只返回 `read` 行。排查遗漏时用同一入口的 `effects` 检查调用边界。

只展开执行线上可唯一定位函数体和入口的自身蓝图调用。按声明类和成员名传播，明确写入会覆盖该路径上的旧值，条件分支合流会保留多个来源。未连接的执行输出按可能的隐式返回处理。外部对象调用、原生实现、动态分派、纯函数内部副作用和递归深层行为未建模。查询沿用显式连线的控制流限制，空结果不证明运行时没有影响。分析超过 65,536 个调用上下文中的节点或累计处理预算时返回错误。

### 条件依赖与变量影响链

`influence` 接受已解析的自身成员读取或写入节点。读取起点适合检查来自入口的值如何影响分支。写入起点只沿可能读到这次赋值的使用位置继续传播。默认分别分析所在图的各个入口，跨调用者查询时用 `--entry` 指定根入口。

```sh
"$tool" bp influence "$pkg" 24 --mount "/Game=$GAME_CONTENT"
"$tool" bp influence "$callee" 18 --entry "$pkg" 12 --mount "/Game=$GAME_CONTENT"
```

每行描述一次传播到达的节点。沿 `parent` 回查 `id` 即可还原一条证据链，起点的 `parent` 为 0。`entry` 和 `calls` 标识根入口与当前调用路径。`consumer` 非零时表示该读取或纯计算限定在指定执行位置求值。相同传播状态只展开一次，合流或循环处仍可看到再次到达的边。行号表示发现顺序。

| kind | 传播依据 |
|---|---|
| `start` | 指定的读取或写入 |
| `member` | 该读取在指定使用位置可能读到上一步的写入 |
| `data` | 数据线从父节点的 `output` 连到本节点的 `input` |
| `control` | 父节点的 `output` 分支决定本节点是否执行 |
| `invoke` | 受控制的自身函数调用可能执行函数内的该节点 |
| `argument` / `return` | 实参进入对应函数体或结果回到同一调用点后继续沿数据线传播 |

控制依赖只分析标准 `K2Node_IfThenElse`。若某节点在一个出口到图退出的所有路径上出现，而分支另有可避开该节点的退出路径，才记录控制边。两个出口都会经过的合流节点不计入直接控制依赖，但仍可通过分支内写入的数据受到影响。无出口的循环不参与控制判断。

分析沿用 `effects` 的接收对象与调用限制。普通计算按节点级依赖传播，可能包含无关输出。参数与返回值按唯一同名引脚匹配，控制决定某个返回节点是否执行时按全部返回输出传播。原生和外部调用只使用可见引脚，不解析内部行为。查询不求解条件真假，结果表示潜在影响。累计遍历超限时返回错误。

## 导出 bootstrap

为同一套引擎、插件和项目模块准备一次知识包，之后直接离线读取未烹饪的 `.uasset`。普通蓝图更新不需要重新导出。参见[采集边界、上游参考工程对照与扩展方案](ue_asset/docs/bootstrap.md)。

编译启用插件的 Editor 目标。以下命令从仓库根目录执行，`UE_CMD` 指向 `UnrealEditor-Cmd`，`PROJECT` 是工程文件绝对路径。

### 全量、增量与分片

```sh
python3 -m venv build/bootstrap-env
. build/bootstrap-env/bin/activate
python3 -m pip install -r ue/VerySL/tools/requirements.txt
cmake -S . -B build -DVSL_BUILD_EXTENSIONS=ON -DPython3_EXECUTABLE="$(command -v python3)"
cmake --build build --target vsl-ue
bundle=build/bootstrap
tool=build/extensions/ue_asset/vsl-ue
python3 ue/VerySL/tools/scripts/export_bootstrap.py "$UE_CMD" "$PROJECT" "$bundle" --stable --probe-k2
python3 ue/VerySL/tools/scripts/export_bootstrap.py "$UE_CMD" "$PROJECT" "$bundle" --stable --probe-k2 \
  --mode incremental --modules BlueprintGraph,UMG
"$tool" bootstrap "$bundle" --module BlueprintGraph > build/k2.tsv
"$tool" bootstrap "$bundle" --pins /Script/BlueprintGraph.K2Node_ExecutionSequence --outputs 4
"$tool" bootstrap "$bundle" --pins /Script/BlueprintGraph.K2Node_CallFunction --function /Script/Engine.KismetMathLibrary:Add_IntInt
"$tool" bootstrap "$bundle" --pins /Script/BlueprintGraph.K2Node_VariableSet --variable /Script/Engine.Actor:Tags
"$tool" bootstrap "$bundle" --pins /Script/BlueprintGraph.K2Node_FormatText --arg Player --arg Score
"$tool" graph "$ASSET" --bootstrap "$bundle" --out build/events.vsl
```

- 全量默认采集全部已加载原生模块。全量加 `--modules` 时，从完整采集结果选根模块并补齐可见的 `/Script/` 模块依赖。自定义版本归入 `Core`。闭包按模块计算，不验证每个类型或资产引用。
- 已有基线时，`--mode incremental --modules A,B` 将筛选传入 UE，仅更新指定模块与全局自定义版本，复用其他模块。新增依赖缺失时停止发布，可将缺项一同指定或全量重采。模块移除、换构建、换平台、采集选项变化或需要更新所有受影响子类时，用无筛选全量。无筛选增量同样重新采集全部，复用内容未变的文件。
- `--layout compact` 默认聚合小模块。`--layout module` 每模块一个目录，可容纳多个文件。`--max-bytes` 默认 4194304，超大单行记录保持完整。每次沿用同一组参数可减少重写。`--stable` 启动两次过滤漂移，`--include-config` 采集配置项，`--probe-k2` 开启模板探针。
- 定向刷新只更新指定模块。修改探针并重编译插件后，使用 `--mode incremental --modules BlueprintGraph,VerySLEditor --stable --probe-k2` 同步模板和插件二进制指纹。采集逻辑影响多个未知模块时重新全量导出。
- `vsl-ue bootstrap "$bundle" --module BlueprintGraph --templates > templates.tsv` 按类、图和动作排序，保留引脚原序。`Fixed` 表示固定引脚，`Initial` 仅记录刚放置时的形态，不能据此补全实例。字段内反斜杠、制表符、回车和换行分别写为 `\\`、`\t`、`\r` 和 `\n`。升级前后用 `diff -u old.tsv new.tsv` 检查模板消失、类型变更及默认值漂移。去掉 `--templates` 可单独检查规则命中和未采集原因。
- 复制整个目录供离线使用。`manifest.vsl` v2 通过 `Blake3` 字段和 `modules/<模块或_shared>/<BLAKE3>.vsl` 文件名校验 32 字节摘要。旧版清单请在新目录全量重建。读取时核验大小、摘要、引擎和平台，未列出的分片不参与加载。单写者发布，确认无旧读者后加 `--gc` 清理过期生成文件。
- `GameplayTagsSettings.ConfigFileName` 在启动时写入工程本机路径，导出保留字段声明，跳过该默认值。其他模块也可能自行写入本机信息，分发前检查实际导出内容。旧包更新后如需分发，另建空目录全量导出，避免带入未引用的旧分片。
- 已有未格式化的 v4 命令导出时，直接运行 `python3 ue/VerySL/tools/scripts/bootstrap_bundle.py build/reflection.vsl "$bundle" --require-complete`。去掉严格选项可生成包含 `Missing` 的部分包。不要将筛选后的输入作为无筛选增量提交。

### 手写 override

分支和项目目录各自可按模块组织多个 `.vsl`，递归读取，显式传入，生成器不写这两个目录。以下为 `overrides/project/Engine/pawn.vsl` 的完整内容。

```vsl
Patch : UEReflection {
  Defaults = [{ Object = "/Script/Engine.Default__Pawn", Class = "/Script/Engine.Pawn",
                Values = [{ Name = "NetPriority", Value = "4" }] }]
}
```

```sh
"$tool" defaults "$bundle" /Script/Engine.Pawn NetPriority --override-bootstrap overrides/project
```

`bootstrap`、`defaults`、`graph`、`scan` 和 `export` 都支持 `--fork-bootstrap` 与 `--override-bootstrap`。基础 → 分支 → 项目，后层优先。默认值按对象或结构、字段、下标覆盖，其他表按主键整行覆盖。同层同键报错，加载失败保留原索引。

### 单文件采集与校验

```sh
cmake -S . -B build -DVSL_BUILD_EXTENSIONS=ON
cmake --build build --target vsl
"$UE_CMD" "$PROJECT" -run=VerySLBootstrap -unattended -NullRHI -NoP4 \
    -Modules=CoreUObject+Engine+UMG -Out="$PWD/build/reflection.vsl"
build/vsl check --profile ue/VerySL/ue_asset/profiles/built-in/bootstrap/ue_reflection.vsl build/reflection.vsl
python3 ue/VerySL/tools/tests/test_bootstrap.py "$UE_CMD" "$PROJECT" build/vsl
```

省略 `-Modules` 导出当前进程已加载的 `/Script/` 包。指定的模块必须有已加载的反射类型，缺失时返回失败并保留旧快照。筛选不会自动补齐外部引用。输出建议使用绝对路径。

快照 v4 的 `Types` 按完整路径排序，记录类、结构体、枚举及包级委托。类只记录自身声明的字段与函数，继承沿 `Super` 查找。容器递归记录元素和键值，参数保留反射顺序、方向及可用的 `CPP_Default_*`。标志位使用十六进制字符串，枚举值使用十进制字符串。

### CDO 默认值

`Defaults` 按对象完整路径 `Object` 存放类默认对象及其默认子对象。每行的 `Class` 指向实例类型。按实际对象查 `Values` 中的 `Name` 和静态数组下标 `Index`，即可取回子类构造函数改写的继承属性。例如 `Default__Actor` 的 `NetPriority` 为 `1`，`Default__Pawn` 的同名属性为 `3`。组件优先查宿主的子对象路径，例如 `/Script/Engine.Default__Character:CollisionCylinder`。

`Value` 是字符串，顶层浮点用 9 或 17 位有效数字，其余使用 UE 属性导出文本。空文本和缺少字段含义不同。只读取对应工程启动后的反射值，无法区分构造函数和后续初始化的影响。跳过过时、瞬态及跳过序列化的字段。配置属性仅在 `-IncludeConfig` 时导出并标记 `Config = true`。快照可能包含本机路径或项目设置，分享前应检查。

### 结构体与领域表

- `StructDefaults` 按 `Struct` 的完整路径存放 UE 独立初始化后的反射字段，格式与 CDO 的 `Values` 相同。它覆盖已加载的 Niagara、RigVM 等模块。宿主构造函数可能改写嵌套字段，读取具体对象时优先使用该对象的值。空列表表示没有可导出的反射值。自定义二进制序列化布局不在此表中。
- `MaterialPins` 记录表达式 CDO 的输入、输出顺序。输入 `Name` 取自 `GetInputName`，能定位反射字段时补 `Field`。输出 `Mask` 的低四位依次代表 RGBA。实例动态添加的引脚需按资产另行处理。
- `MaterialAttributes` 在导出 Engine 模块时记录材质属性 GUID、名称、显示名、类型、着色阶段和四分量默认值。类型和阶段使用对应引擎版本的枚举数值。材质根对象属性如 `BlendMode` 可查 `Defaults` 中的 `/Script/Engine.Default__Material`。
- `PanelSlots` 记录具体面板类 `Panel` 调用 `GetSlotClass()` 得到的 `Slot` 类型。槽属性默认值可查对应槽类的 CDO。
- `Redirects` 按 `Kind`、`Old` 和 `New` 记录可从已加载目标反查并验证的映射。成员路径如 `/Script/Engine.Actor:AddActorLocalOffset`，枚举值用 `::`。离线支持精确映射和包名前缀，不执行任意子串规则。
- `NativeLayouts` 存放当前引擎持久化序列化实测的 `Size` 和字段 `Offset`、`Width`、`Wire`。嵌套名如 `Min.X`。只收录能验证的定长数值结构和曲线键，不使用 C++ 内存偏移。读取其他版本资产前应匹配引擎版本和序列化条件。

### 检查默认值稳定性

部分构造函数生成随机标识。用两个独立进程按相同设置导出原始快照，格式化之前运行以下命令。

```sh
python3 ue/VerySL/tools/scripts/stable_defaults.py first.vsl second.vsl stable.vsl
```

工具保留两次一致的值，对 `Defaults` 和 `StructDefaults` 中发生变化的字段用 `Unstable = true` 替换 `Value`，离线补值应跳过这些字段。两次相同无法保证跨环境稳定。类型、对象、字段顺序或领域表不同会报错。

快照由 [独立引导类型](ue_asset/profiles/built-in/bootstrap/ue_reflection.vsl) 描述。`vsl check` 检查语法和外层字段，集成测试另查 CDO 覆盖、子对象、模块范围和失败保护。快照不包含蓝图资产或未加载模块。

## 离线工具

在仓库根目录构建离线工具，原有输出位置不变。

```sh
cmake -S . -B build -DVSL_BUILD_EXTENSIONS=ON
cmake --build build --target vsl-ue
build/extensions/ue_asset/vsl-ue scan "$UE_CONTENT"
```

### 从 UE 批量导出 EventGraph 供离线处理

启用编辑器插件后，用项目对应的 UnrealEditor-Cmd 导出一次。`-Root` 指 UE 包目录，递归包含蓝图子类。单个蓝图可把 `-Root` 换成 `-Asset=/Game/Example/BP_Sample.BP_Sample`。输出目录需存在，建议使用绝对路径。

```sh
"$UE_CMD" "$PROJECT" -run=VerySLGraphExport -Root=/Game \
  -Out="$PWD/events.jsonl" -unattended -NullRHI -NoP4
```

UTF-8 JSONL 每行一个蓝图，按资产路径排序。版本 1 包含 `version`、`engine`、`asset`、`parentClass`、`graphs`。每个图含 `graph`、`guid`、`kind` 和 `nodes`。节点保留类路径、名称、GUID、位置、注释、引脚和适用的成员引用或 `inputAction`。引脚含类型、默认值、方向和 `links`。对象引用使用路径，空对象通常为 `None`，未绑定输入动作为空字符串。若加载或写入失败，命令返回非零，导出不完整时不发布临时文件。

下游仅需导出文件。`links` 为同图内的 `节点名.引脚ID`，双端都记录，从输出端遍历可避免重复计数。

```python
import json

with open('events.jsonl', encoding='utf-8') as stream:
    for line in stream:
        bp = json.loads(line)
        if bp['version'] != 1:
            raise ValueError(bp['version'])
        for graph in bp['graphs']:
            pins = {n['name'] + '.' + p['id']: p for n in graph['nodes'] for p in n['pins']}
            for source, pin in pins.items():
                if pin['output']:
                    for target in pin['links']:
                        print(bp['asset'], graph['guid'], source, target, pin['category'], pins[target]['name'])
```

导出范围为编辑器加载后的 `UbergraphPages`，包括空图。引用的外部资产仅保留路径，不展开函数体或宏。需要直接解析磁盘资产并计算静态可达性时使用下节命令。

### 直接读写资产正文

```sh
tool=build/extensions/ue_asset/vsl-ue
"$tool" export "$ASSET" --out build/asset.vsl
"$tool" export "$ASSET" --view resolved --mount /Game=Content --out build/resolved.vsl
"$tool" rebuild build/asset.vsl --base "$ASSET" --out build/candidate.uasset
```

默认按 UE 原名写对象。`using` 按完整包路径去重排序，最外层对象按原名排序，便于比较两个版本。同名时保留外部全路径或用 `./` 限定本包引用。子对象直接嵌套，图上按引脚名连线。

`BP_Example_C : Actor` 表示类继承，`Default__BP_Example_C : BP_Example_C` 表示该类的默认实例，`OtherDesk : Desk` 表示沿用已有对象并只写自己的覆盖。冒号右侧写了父类或原型时，按需在对象前用 `#[{ MetaClass = BlueprintGeneratedClass }]` 或 `#[{ Class = MaterialInstanceConstant }]` 保留实际类型，不占用正文的属性名。见[资产正文与继承](ue_asset/docs/ue-asset-representation-architecture.md)。

想看覆盖后的值，用 `--view resolved`。例如子样式只改了颜色，挂载父包所在的内容目录后，还能看到继承的字体和字号。不指定 `--mount` 就只查本包。这个结果只读，修改和重建仍用默认导出的正文。

`export` 和 `patch` 都默认使用 `--view asset`。保留包头摘要、类型元信息、`using`、对象身份与连线；旧正文和旧差量需从原包重新生成。重建需要原包，地图输出用 `.umap`。查原始导入表和版本用 `export --view package`，查物理字段用 `export --view fields`。实改、依赖准备和撤销见[逐路径写回](ue_asset/docs/offline-path-writes.md)。

### 查询和导出 EventGraph

`ASSET` 指向未烹饪的蓝图 `.uasset`。以下示例使用上面生成的快照。需要蓝图类继承时，导出快照应包含 `BlueprintGraph` 等编辑器模块，可省略模块筛选。

```sh
tool=build/extensions/ue_asset/vsl-ue
snapshot=build/reflection.vsl
"$tool" defaults "$snapshot" /Script/Engine.Pawn NetPriority
"$tool" defaults "$snapshot" /Script/Engine.RichCurveKey Time
"$tool" graph "$ASSET" --bootstrap "$snapshot" --out build/events.vsl
build/vsl check --profile ue/VerySL/ue_asset/profiles/built-in/nodes/event_graph.vsl build/events.vsl
"$tool" export "$ASSET" --bootstrap "$snapshot" --view diagnostic --out build/serialized.vsl
```

- `defaults` 支持 `--index N`、`--subobject CollisionCylinder`，值缺失或不稳定时返回失败。`graph` 可省略 `--bootstrap`。两条命令都接受 `--fork-bootstrap` 和 `--override-bootstrap`。依次加载基础、分支和项目层，类型按完整路径整行替换，默认值按对象或结构体、字段和下标覆盖，重定向按种类和旧路径覆盖。
- `graph` 默认读取 `UbergraphPages`，`--functions` 包含函数图。每页保留 `Nodes`、`Links` 和 `Entries`，索引从零开始，`Export` 等 UE 包引用沿用原编号。`Links` 以输出端为起点，区分 `.Exec` 和 `.Data`。从入口沿执行线标记 `.Execution`，再逆向追踪数据来源标记 `.Dependency`，其余为 `.Unreached`。这是静态可达性，不模拟运行时分支。
- 实例引脚优先。`Inferred = true` 表示缺少实例引脚时生成的预览，不生成真实 PinId 或连线。未知节点保留类、GUID、位置和引脚。引脚解码针对优化序列化格式，支持常见文本历史，不执行本地化。遇到不支持的编码、断链或不对称连接，CLI 报错，C++ 提取接口可读取部分结果和诊断。
- `export` 和 `scan` 使用 `--bootstrap` 后可沿父类匹配允许继承的 Codec。节点布局按类和版本读取 `Pins`、`UserDefinedPins` 和 `PureState`。上面的 `--view diagnostic` 保留 `DerivedTailHex` 等底层信息，不能保存。写回见[编辑视图与原包重写](ue_asset/README.md#editing-an-existing-package)和[逐类型验证边界](ue_asset/docs/offline-coverage.md)。
- [字段覆盖表](ue_asset/docs/offline-coverage-fields.csv)分开列出原值编码、实际改值复读、逆改还原和拒绝次数。只读摘要不代表可编辑。使用 `--type obj` 换成非空对象需要匹配的反射与目标类型；绝对偏移可能阻止整包重排。请在隔离副本上写入并用匹配的 UE 编辑器重存复核。

### UE 括号文本默认值

`graph`、节点序列化视图和 `defaults` 的反射字段查询会展开结构体及容器的括号文本。比如 `(Offset=(X=1.5,Y=2.0),Tags=("A,B","C"))` 读为 `{Offset = {X = 1.5, Y = 2.0}, Tags = ["A,B", "C"]}`。已知 Map 的每项包含 `key` 和 `val`。字符串引脚和无法完整解析的值保留原文。

固定数组中的稀疏字段使用带引号的字面成员名 `` `Slot[2]` `` 和 `` `Slot[5]` ``，不把 UE 静态下标当作 verySL 列表位置。重复导出同一字段时保留原文。`(Items=)` 这样的空导出值用 `.EmptyExport` 保留，避免在没有成员类型时把空值猜成空数组。`NSLOCTEXT` 等本地化文本记录 `Kind` 以及 `Namespace`、`Key`、`Source` 等实际参数。`LOCTABLE` 记录表和键，不查询翻译。显式对象引用 `Texture2D'/Game/Art/T.T'` 保留 `Class` 和 `Path`，类型明确的裸对象路径也能识别。

`LOCGEN_*` 支持有序和具名格式化、大小写转换、数字、百分比、货币和日期时间历史。读取的是格式、参数和区域设置，不求值。`Slot[2]<Replace>=1` 读取为 `` `Slot[2]` = {Override = .Replace, Value = 1} ``。可以改 `Value`，操作标记保持原样。平衡完整的未知调用读为 `{Kind = .OpaqueCall, Raw = ...}`，写回不解释也不修改调用原文，外层的其他字段仍可编辑。语法残缺、已知调用参数错误或未知覆写标记仍退回原文。

`rewrite_export_text` 使用引脚类型或 `ExportTextType` 指定元素、键、值及嵌套成员的类型。类型明确时，支持空数组插入以及 Array、Set、Map 和嵌套容器的增删。写回保留未编辑字面量的原始拼写；无类型依据的空数组不猜测元素类型。Set 元素和 Map 键仅在可检查唯一性时允许修改，目前支持布尔、整数和 ASCII 字符串。遇到不支持的新值、重复键或元素、以及覆写值内的容器大小变化，写回失败并保留原数据。节点 `Default` 使用该接口，`Autogenerated` 只读。

### Base64 导出对象

`data_block.hpp` 的 `read_data_block` 和 `write_data_block` 接受直接字符串、带 `Base64:` 前缀的字符串或带 `Base64` 字段的对象。对象可输入单串或分块，写出时每块最多 120 字符。已有 `Digest` 时读取校验 SHA-1，写入重新计算。

将完整导出对象的 `Data` 值以及匹配的包名表、引用表、版本和导出项传给 `decode_export_data(codecs, pkg, exp, data, native, error)`。修改 `native` 模型后调用 `rewrite_export_data(codecs, pkg, exp, data, native, error)`。接口保留属性、对象 GUID 和未编辑的引脚数据，支持修改已有引脚的 `Default` 和版本允许的 `PureState`。无法回读为目标结构时返回失败，原 `data` 保持不变。调用方负责外层包的表项和偏移更新。

### 与 UE 逐项核对

`OBJECT_PATH` 为同一蓝图的 UE 对象路径，例如 `/Game/Example/BP_Sample.BP_Sample`。对照命令读取编辑器加载后的对象，核对图名、节点类与 GUID、引脚名称与 ID、类型类别、方向和双向连接。普通 `K2Node_Event` 还核对入口和事件名。检查脚本按投影入口与 UE 连线重新计算执行流和数据依赖，其他入口分类依赖节点规则。引擎加载时若重建节点，结果可能与磁盘数据有差异。

```sh
"$UE_CMD" "$PROJECT" -run=VerySLGraphReference -unattended -NullRHI -NoP4 \
    -Asset="$OBJECT_PATH" -Out="$PWD/build/reference.json"
python3 ue/VerySL/tools/scripts/check_event_graph.py build/reference.json build/events.vsl
```

### C++ 扩展入口

- [UeAssetExtension](ue_asset/include/vsl/ext/ue_asset/ue_extension.hpp) 的 `load_snapshot(model, error)` 和 `load_files(layers, error)` 同时加载反射、原生布局与 Codec 父类查询。`load_reflection` 兼容调用 `load_files`。通过 `reflection()` 查类型、继承成员、重定向和默认值。精确存在的类型优先，显式 `resolve` 可查映射。
- [NativeLayoutRegistry](ue_asset/include/vsl/ext/ue_asset/native_layout.hpp) 的 `decode` 读取定长小端字节并生成 VSL 值。`codecs().register_custom_hook("project.vector", layouts().make_hook("/Script/CoreUObject.Vector"))` 可将只读布局挂到 `Wire = .Custom` 的 `CustomOp`。自定义 `decode_vsl` 返回单个 VSL 值，支持结构体或列表。`u64` 以十进制字符串保精度。
- [GraphNodeRegistry](ue_asset/include/vsl/ext/ue_asset/graph_node_registry.hpp) 按完整类路径匹配[节点规则](ue_asset/profiles/built-in/nodes/blueprint)。命令行 `--nodes <目录>` 可指定整套规则。优先在 VSL 中绑定[动态展开](ue_asset/docs/graph-node-registry.md)，缺少查询能力时通过 `register_source` 注册数据源，再用 `load_text` 或 `load_directory` 加载规则。`extract_blueprint_graphs` 负责解码，`project_event_graphs` 负责生成投影。
