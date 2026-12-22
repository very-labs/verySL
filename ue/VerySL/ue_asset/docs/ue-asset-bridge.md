# UE Asset Bridge 读取进展与规划

本文维护编辑器资产读取的实现状态、设计决策和下一步验收条件。更新能力时同步更新本页、[使用示例](../README.md) 和对应测试。[资产表示设计](ue-asset-representation-architecture.md) 描述长期目标。

## 已实现的读取链路

UE Asset Bridge 是 UE 包格式与 verySL Model 之间的中间层名称。目前由 Package Reader、Tagged Properties、CodecRegistry 和导出器协作实现，尚未引入同名统一 API。

1. **物理布局**。独立读取编辑器包的摘要、名称表、导入导出表和序列化数据。分别记录 UE4、UE5、Licensee、CustomVersion、Flags、保存及兼容引擎版本。保存记录缺失时保留未知。安装版本不能替代逐包记录，分支与 CL 也无法认证来源。
2. **对象与字段**。读取可识别的属性和原生尾部。导入类先匹配包限定名，再尝试短名。本包类从正索引解析。`Prefix` 缺省为 `UObjectGuid`，没有该前缀的布局显式指定 `None`。直接调用 `decode_tail` 时传入去掉前缀的负载。
3. **资产视图**。默认 `export` 解析属性流。布局完整消费后，`NativeFields` 只收录可投影的字段。`Bytes`、包含字节块的容器和自定义 Hook 输出仅供序列化侧使用。布局拒绝或缺失时省略原生字段，保留已读出的属性。资产不导入 Codec，也不按布局名发起调用。

### 序列化上下文与诊断

宿主可向 `export_package_to_model` 传入独立的 `SerializationContext`。每次调用重置上下文，按导出表索引保留完整对象字节、属性错误和尾部解码结果。即使导出为空也保留索引。省略上下文时源字节仍由 `PackageData` 持有。资产视图保留包表和版本信息，属性解码器原有的未知属性占位规则独立于 Codec。

CLI 通过 `--serialization-view` 显式切换到 `export_serialization_model`。需要制作二进制补丁时省略 `--decode-props` 和所有布局目录参数，保留完整 `TailHex`。诊断时加 `--codecs`，成功可见 `DecodedTail`、`Schema` 和 `RawHex`，未知类型保留 `ObjectTailHex`，拒绝另附 `TailError`。属性流失败时保留 `TailHex`。资产视图和解码诊断视图均不能独立重建原包，当前重建器不会将 `NativeFields` 的修改写回原生字节。
4. **语义边界**。只把实际序列化的值视为文件事实。默认值可能来自 CDO、继承、构造逻辑或项目配置。缺少证据时保留未知，未来投影需标注值的来源。

## 结构化布局与迁移

统一使用 verySL 的枚举、节点和数值。注册时把声明转为递归布局和条件记录。二进制读取直接遍历记录。名称、GUID、类路径和 Hook ID 是数据，可以继续使用字符串。新增扩展同样遵守这一约束，避免在字符串中嵌入类型、谓词或操作脚本。

### Bootstrap 与业务隔离

`profiles/built-in/bootstrap/` 只存放引导类型定义。[包模型](../profiles/built-in/bootstrap/ue_base.vsl)、[反射快照](../profiles/built-in/bootstrap/ue_reflection.vsl) 和 [Codec 元类型](../profiles/built-in/bootstrap/ue_codec.vsl) 由 UE 扩展按清单加载到独立索引。宿主业务 Profile 可以同时拥有自己的 `UEPackage`、`CodecSchema` 等同名类型。需要查询引导定义的调用方使用 `UeAssetExtension::bootstrap_profile()`。业务节点仍由宿主处理。

| 目录 | 内容与加载边界 |
|---|---|
| `profiles/built-in/bootstrap/` | 仅放元类型、装饰器和 Trait。业务 Codec 禁止声明 `/ue/bootstrap` 及其子包 |
| `profiles/built-in/serialization/codecs/` | 具体资产的读布局。只向 `CodecRegistry` 注册。CLI 的 `--codecs` 指向此目录或项目专用布局目录 |
| `profiles/built-in/nodes/` | 图节点和业务绑定，进入宿主业务 Profile |
| `profiles/built-in/serialization/versions/`、`profiles/built-in/serialization/generated/` | 手工维护的版本常量和生成的版本数据，独立于引导加载 |

### UE 身份和内置目录

`profiles/built-in/` 表示随扩展发布的文件。目录名不会写入 UE 对象路径。只要 UE 有原生身份，反射类、结构体、枚举、资产和字段均沿用 UE 的路径和拼写。原生类例如 `/Script/CoreUObject.MetaData`、`/Script/Engine.DataTable`，项目模块例如 `/Script/Example.Item`。资产沿用实际挂载点和对象名，例如 `/Game/Items/BP_Item.BP_Item_C`。不要把项目插件统一改写到 `/Game`。本包导出类当前只从正索引取得对象名，缺少包路径时不拼造完整路径。

`/ue/bootstrap/codec` 描述扩展自身元类型，`/ue/codecs/metadata` 描述读布局。两者均不代表 UE 反射类。内置布局只以完整 `TargetClass` 注册。项目仍可显式声明短名作为通用回退，可能匹配多个模块，建议优先使用完整路径。

**迁移**。将原 `profiles/` 下的自带目录移至 `profiles/built-in/`。宿主构造参数仍指向 `profiles/`，CLI 改指 `profiles/built-in/serialization/codecs/`。旧 `/ue/core`、`/ue/codec` 引用分别改为 `/ue/bootstrap/core`、`/ue/bootstrap/codec`。宿主通过扩展的独立索引查询引导类型。直接调用 `find_for_class`、`decode_tail`、`encode_tail` 查询内置布局时传完整路径。扫描报告中的内置目标同步显示完整路径。

### 布局扩展与替换

当前每个类只支持一种尾部布局，完整 UE 目标路径即可标识替换对象。CLI 与宿主使用同一加载器。各目录递归排序读取，仅允许放布局文件。按下表顺序整批校验并发布，命令行参数位置不改变层级。任意文件失败时保留原注册表。

| 层 | CLI | 宿主 `codec_directories` | 冲突规则 |
|---|---|---|---|
| 内置与新增 | `--codecs` | `additions`，宿主另自动挂载内置布局 | 项目可新增类，同一目标重复即报错 |
| 引擎分支 | `--fork-codecs` | `fork_overrides` | 只能整份替换已存在的完整目标 |
| 项目 | `--override-codecs` | `project_overrides` | 在分支之后整份替换，同层重复即报错 |

```sh
build/extensions/ue_asset/vsl-ue scan "$UE_CONTENT" \
  --codecs ue/VerySL/ue_asset/profiles/built-in/serialization/codecs \
  --codecs "$PROJECT_READERS" \
  --fork-codecs "$FORK_OVERRIDES" \
  --override-codecs "$PROJECT_OVERRIDES"
```

未使用的层可省略。项目新增布局与替换布局分别挂载，避免因文件顺序意外覆盖。覆盖不会合并旧字段，也不会改写内置文件。参见[分层测试](../tests/test_ue_asset.cpp)和[项目替换样例](../tests/fixtures/codecs/project/item.vsl)。

**后续规划**。引擎事实表需要单独设计按字段合并、整组替换和引擎版本溯源。若后续一个类支持多个序列化阶段，再将阶段纳入注册键。当前覆盖只作用于 Codec，不影响引导类型、节点和版本数据。

### UE 命名空间与作用域

UE 扩展沿用 `package /ue/...`。布局类型归属 `/ue/bootstrap/codec`，项目仍用自己的 `package`。不占用普通标识符 `UE`，不向 verySL 核心注入全局名字。以下规则只适用于 `CodecRegistry` 独立加载的声明。普通文档仍遵循 [verySL 引用规则](../../../../docs/spec.md)。

| 场景 | 解析规则 |
|---|---|
| 没有 `using` 或只导入 `/ue/bootstrap/codec` | 在 Schema 和字段的类型位置，分别允许 `CodecSchema` 和 `CodecField` 简写 |
| 文件内同名根声明 | 该短名被遮蔽，包括后置声明。显式指定 `/ue/bootstrap/codec/CodecSchema` 或 `/ue/bootstrap/codec/CodecField` |
| 布局体内有名为 `CodecField` 的成员 | 只影响所在布局的字段类型简写，不影响兄弟布局 |
| 导入其他包 | 独立加载器无法查询其他包导出表，要求两个类型写绝对路径，避免导入顺序决定结果 |
| `Wire` 槽位 | `.NameProperty` 只从 `CodecWire` 取枚举成员，也可写 `/ue/bootstrap/codec/CodecWire.NameProperty`。普通同名字段不参与枚举查找。裸名、祖先路径和其他包的枚举均拒绝 |
| 扩展边界 | 每份文本独立作用域，不继承其他文件的导入。限定名只解决声明引用，重复 `TargetClass` 仍拒绝注册 |

混合包示例中，字段名和枚举值可以相同。`TargetClass` 是 UE 对象路径，独立于 verySL 包路径。

```vsl
package /project/readers
using /ue/bootstrap/codec
using /project/types

ItemTail : /ue/bootstrap/codec/CodecSchema {
    TargetClass = "/Script/Example.Item"
    NameProperty : /ue/bootstrap/codec/CodecField { Wire = /ue/bootstrap/codec/CodecWire.IntProperty }
    Label : /ue/bootstrap/codec/CodecField { Wire = .NameProperty }
}
```

未来接入工作区解析器时，按解析得到的包和声明身份识别类型。保留绝对路径作为稳定引用。独立加载器当前不解析外部包内容，也不支持任意 `UE.X` 别名。

### Wire 命名原则

UE 标识符采用反射系统实际给出的名称和大小写。类和结构体取反射对象名，属性取属性类名，字段保留原名。保留反射名自带的前缀，例如枚举名中的 E。不要根据 C++ 名称机械增删首字母。类路径仍使用包中记录的完整路径，如 `/Script/Engine.Blueprint`。

| 来源 | 当前 Wire 枚举 | 迁移前 |
|---|---|---|
| 属性类 | `.NameProperty`、`.StrProperty` | `fname_idx`、`fstring` |
| 属性类 | `.IntProperty`、`.ByteProperty`、`.FloatProperty` | `int32`、`uint8`、`float` |
| 容器属性类 | `.ArrayProperty`、`.MapProperty` | `array`、`map` |
| 脚本结构体 | `.Guid` | `fguid` |
| Bridge 专用布局 | `.PackageIndex`、`.Bool32`、`.Bytes`、`.Custom` | `package_idx`、`bool32`、`bytes`、`custom` |

`Wire` 是原生尾部的布局选择器。借用属性类名只说明值的种类，不会额外读属性标签，也不会自动套用反射属性的容器差量序列化。`NameProperty` 消费名称索引和实例编号。`PackageIndex` 表示有符号 32 位包索引，零为空，负数指向 Import，正数指向 Export。`Bool32` 固定读取四字节，不能由反射布尔类型推断宽度。

当前声明只接受[元类型表](../profiles/built-in/bootstrap/ue_codec.vsl)列出的拼写。旧布局名需迁移。自定义 Hook ID、类路径、版本名是数据，保持原值。

### 当前可用声明

```vsl
package /example/bridge
Example : CodecSchema {
    TargetClass = "/Script/Example.Inventory"
    Groups : CodecField {
        Wire = .MapProperty
        Key { Wire = .NameProperty }
        Value {
            Wire = .ArrayProperty
            Element { Wire = .PackageIndex }
        }
        When { MinUE5 = 1008, Custom = "EditorObject", MinCustom = 3 }
    }
}
```

| 声明 | 加载时检查 |
|---|---|
| 标量 | `Wire` 必须是已知枚举，禁止容器成员和 `CustomOp` |
| `.ArrayProperty` | 必须且只能有一个 `Element` 布局 |
| `.MapProperty` | 必须同时有 `Key` 和 `Value`，键为标量，成员顺序任意 |
| `.Custom` | 仅允许字段顶层，必须有非空 `CustomOp`。实际 Hook 在调用时查找 |
| `When` | 仅允许字段顶层，非空，全部条件同时满足才读取 |
| `MinUE4`、`MinUE5`、`MinLegacy` | 32 位有符号整数下界，只有 Legacy 可为负 |
| `AnyFlags` | 非零 32 位无符号掩码，任意一位命中即可 |
| `Custom`、`MinCustom` | 名称或 GUID 与非负下界成对出现，版本缺失时条件不成立 |
| `HasCustom`、`MissingCustom` | 检查版本项存在或缺失，同名条件不可矛盾 |

每个布局最多八层容器。字段顺序决定读序。重复成员、错误参数、重复目标和无效条件使加载失败，同一份文本不会部分注册。配置目录可重复传入 `--codecs`，各目录内递归排序加载。参考[元数据布局](../profiles/built-in/serialization/codecs/metadata.vsl)、[数组和 Hook](../profiles/built-in/serialization/codecs/blend_space_1d.vsl)、[注册校验测试](../tests/test_ue_asset.cpp)。

**迁移会影响项目自定义声明**。带引号的 Wire 改为枚举。旧 ElemWire 改为 Element 子节点。旧字符串映射改用两个 `.StrProperty` 子布局。旧 When 字符串改为条件节点。当前结构化条件只覆盖表列出的组合，旧式或运算、任意比较等没有自动迁移，加载时明确拒绝。新增条件应先扩展元类型、注册校验、执行逻辑与测试，再更新声明。

## 真实样本基线

本机 UE 5.8.4 Engine/Content 的 5,247 个资产与 14 个地图均通过包解析。55,515 个 Export 中 51,589 个通过属性流解析，共 284,073 条属性。保存记录中 3,085 个为 5.3.0，1,505 个为 5.0.0，17 个未知。官方 Cube 样本记录为 5.0.0，导出可见 `PackageLocalizationNamespace`。

| 非空尾部 | 完整消费 | 布局拒绝 |
|---|---:|---:|
| MetaData | 5,009 | 0 |
| ObjectRedirector | 92 | 0 |
| MaterialInstanceConstant | 65 | 61 |
| BlendSpace1D、CurveFloat、SubUVAnimation、UserDefinedEnum 合计 | 0 | 13 |

另有 46,349 个未注册尾部，包括可能仅有 GUID 标记的对象。此统计只覆盖属性流读取成功且有剩余数据的 Export。旧元数据布局仅匹配 14 个样本，按对象映射、根映射及 EditorObject 版本分支修正后匹配 5,009 个。结构化声明迁移前后全量扫描统计逐行一致。字节消费完整无法单独证明字段语义正确。

复测时从仓库根目录执行以下命令，`UE_CONTENT` 指向本地引擎内容目录。

```sh
cmake --build build -j 8
ctest --test-dir build --output-on-failure
build/extensions/ue_asset/vsl-ue scan "$UE_CONTENT" --codecs ue/VerySL/ue_asset/profiles/built-in/serialization/codecs
```

## 项目索引与更新

`AssetIndex::refresh` 每次接收完整挂载集合，遍历 `.uasset` 与 `.umap`，跳过符号链接。文件路径、大小和修改时间均未变化时复用内存记录，返回解析、复用和删除数量。恢复旧时间戳或同大小覆盖时传 `force=true`。重复根、包名冲突、导出身份冲突、读取或包解析失败保留旧索引。单次 CLI 调用从头构建，常驻进程可重复刷新，亦可用 `put` 和 `erase` 更新单包。只保存索引记录，原始包字节在提取后释放。

`owner` 返回对象实际所在包，支持外部对象的 Outer 指向地图。`AssetGraph` 固定构造时的索引快照，反向表与原记录共享引用。`edges` 的指针依赖图的生命期，刷新后请重新构造图。详见[查询示例](../../README.md#项目依赖查询)。

当前提取导入表、软对象路径表、Class、Super、Outer、Template、重定向、可识别的对象属性和对象数组。属性块读取失败保留表级证据。任意嵌套容器、原生负载、序列化前置关系、可搜索名称和 Asset Manager 管理关系仍可能缺失。不能仅凭无反向边判定资产可安全删除。

## 后续计划与验收条件

| 阶段 | 交付与验收 |
|---|---|
| B1 扩展注册 | 在已有读取注册表上区分读取、保留未知、解析依赖、投影等能力。按模块、版本和适用范围发现冲突，明确诊断未知与不适用 |
| B2 类型与对象身份 | ClassOracle 从本包 SuperIndex、项目索引、可选外部声明查询继承，返回是、否、未知。处理循环和越界。复用父类布局须显式授权。TypeProvider 补足缺失的 Struct 和属性类型 |
| B3 资产依赖 | 已实现多根索引、引用来源、正反查询、闭包、循环、缺包与重定向。后续扩展更多引用来源并与编辑器交叉验证 |
| B4 读取扩展 | 拆分属性与原生尾部扩展。按真实拒绝样本增补布局和边界条件。区分 GUID 标记与实际负载 |
| B5 领域投影 | 优先验证 Blueprint 节点、引脚、连线及 Material 表达式、父材质、参数关系。投影共享对象身份并保留原始字段来源 |
| B6 交叉验证 | 固定跨版本样本，分别对照包结构、字段值、引用目标与图语义，保存拒绝原因和回归样本 |
| B7 离线写入 | 暂缓。读取验证通过不授予写入能力 |

依赖图应区分硬引用、软路径、类与父类、模板、Outer、序列化前置关系、可搜索名称和管理关系。管理关系可能依赖 Asset Manager 的外部配置。缺少证据时保持未解析状态，查询结果需说明已索引范围。

未来写入要分别注册局部修改、重建、新建和迁移能力。每项能力需限定类和版本，验证名称与对象索引重映射、外部 BulkData、注册表和摘要、未知区域的偏移依赖、生成类与 CDO 一致性、跨包修改事务和失败回滚。当前不增加资产写入路径。

基础读取无需额外工具或引擎导出。
