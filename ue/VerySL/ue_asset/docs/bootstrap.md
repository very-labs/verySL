# 导出 bootstrap

目标是让装有 verySL 的机器拿到匹配的 bootstrap 和原始未烹饪资产后，离线解析并解释资产。生成端可用 `UnrealEditor-Cmd` 无界面启动。普通蓝图改动只需重读受影响的包及依赖。无需先在 UE 内打开或遍历每个蓝图。

以下以上游参考工程 `d0853d13` 和 verySL v4 快照为基准。全量与增量采集、目录分片和覆盖示例见[插件说明](../../README.md)。

## 1. 按知识来源划分

“需要 UE”指为了对齐目标构建，首次取得这项事实需要运行对应的引擎代码。已有相容快照可直接复用。读包头、已保存的引脚和连线无需先具备所有表。

| 数据 | 取得方式 | verySL 现状与缺口 |
|---|---|---|
| 原生类、结构、枚举、接口、委托、属性、函数、参数方向和默认参数 | 在目标进程读已注册反射。头文件或 UHT 产物可补声明，不能证明模块已加载 | `Types` 携带 K2 元数据。清单按模块记录依赖闭包和缺项 |
| 构造后的 CDO、默认子对象、结构体初始化值 | 运行构造与初始化。子类、宿主、配置均可能改变结果 | `Defaults`、`StructDefaults` 已有。按具体对象路径、字段、数组下标查，独立两次启动检测漂移。空值、未知、不稳定分开 |
| 面板实际槽类、材质表达式默认输入输出、材质属性表 | 调用虚函数、读取已初始化注册表 | `panel_slot`、`material_pins`、`material_attribute` 离线查询。槽和材质根默认值复用 CDO，实例变化另读资产 |
| 原生结构的持久化字节顺序和宽度 | 需要 UE 才能直接测其序列化行为。可替代方案是人工实现并用样本验证 | `NativeLayouts` 已覆盖部分固定布局。只对验证过的版本和归档条件生效，不能用内存偏移或当前构建推断所有历史包 |
| K2 节点类、所属模块、基类及标志 | 从已有反射索引离线筛出派生类。初始化模板需在采集时运行 UE | `K2Nodes`、`K2Actions` 和 `vsl-ue bootstrap` 覆盖报告。旧快照按继承补类目录 |
| 重定向、版本与配置 | ini 声明可离线提取。代码注册、配置合并后的有效映射与自定义版本注册表需运行 UE 才能直接观测 | `Redirects` 从已加载目标反查，可能漏旧名。补配置来源、优先级及未解析记录。解码以包记录的版本为准 |
| 原生尾部、条件分支、动态引脚变化、标题和控制流分类 | 离线 VSL 规则、C++ 处理器、源码与样本回归 | 反射不会给出任意 `Serialize`、`AllocateDefaultPins` 或 `ExpandNode` 的实现。保留未知字节和诊断 |
| 项目蓝图类型、宏接口、时间轴轨道、输入动作、节点实例和连线 | 从当前包及依赖包构建项目索引，必要时另取 UE 编译结果做对照 | 已有 EventGraph 实例读取。依赖未解析时标明缺哪个包。工程索引随内容变动单独刷新 |

## 2. 上游参考工程的实际分工

以下路径相对上游参考工程仓库，模块与文件名均为通用占位符。

- `Source/RefEditor/Private/RefEngineTables.cpp` 的 `DumpAll` 写 10 张表，覆盖材质 4 项、原生结构布局、Niagara / RigVM / 嵌套结构默认值、槽默认值和槽类。`RefSchemaExporter.cpp` 另有 `ExpandReferenceClosure`，用于补齐选定模块所引用的类型。
- `Schema/bootstrap/class_redirects.ref` 的文件头注明从引擎与插件 ini 生成。`native_wire_widths.ref` 和 `native_tail_members.ref` 明确为人工维护。`Source/RefCore/Public/RefBootstrapTable.h` 提供通用加载和引擎版本读取。目录名不能用来判定哪些数据由 UE 自动生成。
- `Schema/_nodes/k2node_titles.ref` 用属性和引脚插值表达标题及执行模式。`RefEditorAPI.cpp` 创建节点时仍依赖具体上下文，例如 Timeline 依赖轨道模板。上述导出入口没有生成一套覆盖任意 K2 节点的动态算法。

## 3. 在 verySL 内扩展

`VerySLBootstrap` 负责采集，`bootstrap_bundle.py` 负责发布。离线扩展使用 `BootstrapRegistry`、`NativeLayoutRegistry`、`GraphNodeRegistry` 和 Codec。所有新增表均为 v4 可选表。

1. **采集与清单**。编辑器模块实现 [IVerySLBootstrapCollector](../../Source/VerySLEditor/Public/IVerySLBootstrapCollector.h)，启动时用 `IModularFeatures::Get().RegisterModularFeature(IVerySLBootstrapCollector::FeatureName(), &Collector)` 注册，退出时对应注销。`Domain()` 唯一，`Version()` 为正，`Collect` 输出选中模块内按键唯一的字符串字段。公共入口负责排序和冲突检查，失败停止发布。离线用 `extension(module, domain, key)` 查版本和值。
2. **离线合成**。生成事实、人工 VSL 规则和项目资产索引分开存储。事实沿用 engine → fork → project，类型整行覆盖，默认值按字段和下标覆盖。规则独立按完整类路径绑定处理器，保留来源，禁止生成器覆盖人工表。布局构建不匹配时拒用相应布局。VSL 作可审阅源，可由离线工具打包为 VSLB。
3. **领域消费**。`build_module` 返回平台、插件版本和基于构建、模块二进制与插件描述符的 BLAKE3 指纹。`BinaryAvailable = false` 时无法核对二进制。`custom_version` 按 GUID 查当前注册版本，实际读包仍以包头为准。`k2_actions` 枚举模板，`k2_action` 按类、动作、图类型检索。

### 项目生成类和属性声明

从与原包匹配的工程采集引擎模块，再单独采集已挂载的生成类。`-GeneratedClasses` 和 `-Modules` 互斥。列表每行一个区分大小写的完整对象路径，例如 `/Game/Example/BP_Actor.BP_Actor_C`，不要传包路径、脚本类、子对象或通配符。

```sh
"$UE_CMD" "$PROJECT" -run=VerySLBootstrap -GeneratedClasses="$LIST" \
  -Out="$out/generated.vsl" -unattended -nop4 -nullrhi
"$tool" export "$asset" --bootstrap "$BUNDLE" --override-bootstrap "$out/generated.vsl" \
  --view fields --out "$out/fields.vsl"
```

采集器核对加载后的对象路径及公开、非临时、已编译的顶层生成类，沿生成类父链去重，并采集直接声明为属性类型且以该类为 Outer 的子结构。原生父类另由引擎模块快照提供。缺少插件、模块或父类时不要用猜测的类、签名或函数补齐。增量采集不编译或迁移目标包；编辑和复验须加载相同的层。

类型、属性和函数的 `Flags` 是以 `0x` 开头的 1 至 16 位十六进制字符串。缺少标记不能证明类可实例化；显式给出空值、溢出或残缺的标记会使整次加载失败，不替换当前索引。给角色、控制器、HUD、游戏模式和实例网格组件选择创建类时，核对真实类路径和继承，拒绝抽象、弃用或已有替代版本的类。仅作筛选的基类不要求可创建。`CPF_NonNullable` 禁止置空；`CPF_NoClear` 控制编辑器按钮，遵循编辑器权限的计划入口也会检查它。

`Fields` 和 `DeprecatedFields` 分列，后者只包含仍可序列化的弃用属性，不表示当前运行逻辑仍然读取该属性。`ClassProperty`、`SoftClassProperty` 的目标取 `MetaClass`；委托保存签名函数。属性及其元素可带 `AllowedClasses`、`DisallowedClasses`、`ExactClass`、`MustImplement`、`GetAllowedClasses`、`GetDisallowedClasses`、`RequiredAssetDataTags`、`DisallowedAssetDataTags`。离线端不能执行动态筛选器；不能验证时拒绝相关的[软路径准备](offline-imports.md)。

### EventGraph 的最小路径

UE 5.8.4 的一次 v4 快照中，沿 `Super` 查到 292 个 `UK2Node` 派生类，排除基类本身。按 `CLASS_Abstract` 排除抽象类后剩 266 个，其中包括动画图节点。将 66 条规则的完整类路径与这些类及其父类逐项比对，结果如下。

| 统计范围 | 非抽象派生类 | 本类有规则 | 仅祖先有规则 | 均无规则 |
|---|---:|---:|---:|---:|
| 本次已加载模块 | 266 | 63 | 36 | 167 |
| 其中 BlueprintGraph 模块 | 108 | 57 | 15 | 36 |

这些数字只表示类路径交集。祖先有规则不保证语义适用，非抽象也不代表可在 EventGraph 放置。可先用 `K2Node_GetDataTableRow`、`K2Node_GetClassDefaults`、`K2Node_AddComponentByClass` 研究依赖表、类和组件变化的引脚。两个 DMX 规则的类未出现在本次快照，需单列为环境差异。

| 节点 | 可复用知识 | 随资产读取或离线计算 |
|---|---|---|
| Branch、Sequence | 类继承、执行模式、Branch 固定模板和 Sequence 初始模板 | 保留实例输出数量和顺序 |
| CallFunction、事件、变量 | 成员签名、纯函数标志、默认参数、元数据 | 结合成员引用、宿主和实际连线推导。现有处理器遇到 `ExpandEnumAsExecs` 会跳过普通函数预览 |
| 通配符、Select、SpawnActor | 类型约束、可暴露属性标志、特定处理器 | 结合连接类型、选定类、枚举和实例配置求解 |
| 宏、Timeline、Enhanced Input | 节点族规则及所需依赖种类 | 分别读取宏隧道接口、轨道、动作资产，禁止将样例的引脚集合固化为类定义 |

`-ProbeK2` 在临时 Actor 蓝图的 EventGraph 用节点生成器初始化默认动作。UE 5.8.4 实采 15 个模板、59 个引脚。`Static = true` 包括 IfThenElse、Self、InputTouch、InputKey、InputAction 和三种异步资产加载节点。`Static = false` 记录 Sequence、MultiGate、DoOnceMultiInput、FormatText 及三种 Switch 的初始形态，供查询和版本比较，不参与模板补全。其余类保留未探测原因。真实实例优先，模板不能生成真实 PinId、对象包索引或连线。菜单变体、动态引脚和其他宿主仍需具体上下文。

## 4. 回归验证

`test_bootstrap_bundle.py` 可传真实 v4 快照检查每条记录的往返、依赖、模块删除和增量复用。`test_bundle_cli.py` 从 Python 发布到 C++ 读取，检查层次覆盖、同层冲突、路径、版本与摘要。`check_event_graph.py` 将离线图与 UE 实例对照。UE 对照数据只用于测试。
