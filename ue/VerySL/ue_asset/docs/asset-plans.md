# 用 verySL 直接改写已有 `.uasset`

`vsl-ue apply-offline` 在内存中读取原包、执行计划、重写二进制并复读，最后生成一个新文件。它不启动 UE，不调用 `SavePackage`，也不需要先导出整个资产。没有合适的基线时，可用另一路 `vsl-ue plan` + 编辑器插件创建资产。两条路径共享步骤定义，但能力不同。

## 跑通一次字符串表修改

从仓库根目录执行。用 `-DVSL_BUILD_EXTENSIONS=ON` 配置 CMake，构建 `vsl-ue`。以下路径适用于单配置构建。`GAME_CONTENT` 指向隔离工程的 `Content` 目录；每次运行使用空输出目录。

```sh
tool=build/extensions/ue_asset/vsl-ue
ex=ue/VerySL/ue_asset/examples/string-table
out=build/asset-demo
mkdir -p "$out"
src="$GAME_CONTENT/Example/ST_Example.uasset"
```

源包为 `/Game/Example/ST_Example`，包含 `Hello` 和 `Leave` 两个键。已有这个源包可以跳过下段。三个示例是**独立的计划**，不是顺次应用的补丁。

**仅当需要创建基线时**，在启用并构建好 VerySL 插件的空工程中运行。`UE_CMD` 是匹配的 `UnrealEditor-Cmd`，`PROJECT` 是该工程的 `.uproject`，Python 需安装 [blake3](../../tools/requirements.txt)。这里的 `--publish` 明确允许创建工程资产，已有同名包时会拒绝。

```sh
"$tool" plan "$ex/create.vsl" --new --out "$out/create.json"
python3 ue/VerySL/tools/scripts/apply_asset.py "$UE_CMD" "$PROJECT" "$out/create.json" --publish
```

**离线写入**。两条命令都读原包，分别输出不同的候选包，不修改工程。`changed=1` 表示字节已变化；同时输出候选包的 BLAKE3。再次运行请换新文件名。

```sh
"$tool" apply-offline "$ex/edit.vsl" --base "$src" --out "$out/edited.uasset"
"$tool" apply-offline "$ex/native.vsl" --base "$src" --override-codecs "$ex/overrides" --out "$out/native.uasset"
```

- [日常编辑](../examples/string-table/edit.vsl)将 `Hello` 改成“你好！🌍”，保留原备注 `Title`，添加带中文备注的 `New`，删除 `Leave` 及其元数据。通过 `StringEntry`、`RemoveString` 表达增删改，不必列出整张表。
- [路径编辑](../examples/string-table/native.vsl)只改 `Hello` 的 `Source`。`Leave`、开发者备注和元数据仍在。[项目布局](../examples/string-table/overrides/table.vsl)引用[内置布局](../profiles/built-in/serialization/codecs/string_table.vsl)的 `EditorStrings`，仅授权正文集合。该例要求带备注的编辑器布局：`FortniteMainBranch >= 260` 且没有过滤编辑器数据。改用 `Schema = StringTableTail` 时去掉 `--override-codecs`。

```vsl
package /Game/Example/ST_Example

Edit : UEApply { Class = /Script/Engine.StringTable, Steps = [Put] }
Greeting = "你好！🌍"
Which = ["Hello", "Source"]
Put : NativeSet { Schema = CustomTable, Field = EntriesWithNotes, Path = ${Which}, Value = ${Greeting} }
```

**从归档直接写入**。`--manifest` 和 `--store` 一起替代 `--base`，无需先还原临时文件。下面两个结果应逐字节一致。若使用二进制计划，先用 `build/vsl pack "$ex/edit.vsl" "$out/edit.vslb"`，再以该文件替代文本输入。

```sh
"$tool" archive "$src" --store "$out/objects" --out "$out/base.vsl"
"$tool" apply-offline "$ex/edit.vsl" --manifest "$out/base.vsl" --store "$out/objects" --out "$out/from-library.uasset"
cmp "$out/edited.uasset" "$out/from-library.uasset"
```

**可选：用 UE 只读验收**。这里的 `plan` 重新读取原件并生成核验条件，不执行改写。脚本先在原件上记录受保护对象，再由独立进程按原包身份载入候选副本。不会用 UE 重存候选，也不会发布它。

```sh
"$tool" plan "$ex/edit.vsl" --base "$src" --out "$out/check.json"
python3 ue/VerySL/tools/scripts/apply_asset.py "$UE_CMD" "$PROJECT" "$out/check.json" --offline "$out/edited.uasset"
```

此处只核验计划指定的结果和受保护清单，不证明任意其他差异都已获准。`NativeSet` 是纯离线步骤，不能编成编辑器 JSON。核验 `native.uasset` 时要用等价的 `StringEntry` 计划，只改 `Hello`，不要使用包含增删操作的 `edit.vsl`。可参照[验收用例](../../tools/tests/test_editor_apply.py)。

## 如何组合计划

一份 `.vsl` 或 `.vslb` 描述一个 `/Game/` 包，只有一个 `UEApply`，`Class` 是完整的 `/Script/` 类路径。可用 `Parent` 核对蓝图父类，`RowStruct` 核对行结构；新建数据表必须给出 `RowStruct`。有基线时自动计算原件全部字节的摘要；要锁定某次修订，在 `UEApply` 里显式给出 `SourceBlake3`，否则重新编译时会绑定当次输入。

```vsl
package /Game/Example/DT_Example

Edit : UEApply { Class = /Script/Engine.DataTable, RowStruct = /Script/Engine.MirrorTableRow, Steps = [Rows] }
Rows : UEGroup { Steps = [First, Second] }
Label = "Left"
First : Row { Name = "Pair", Value = { Name = ${Label}, MirroredName = "Right", bEnabled = true } }
Second : Row { Name = "Other", Value = { Name = "Fixed", MirroredName = ${Label} } }
```

- `Steps` 依次展开步骤或 `UEGroup`。`${Label}` 引用局部常量，也可组合列表、记录和路径。计划不导入其他文件；二进制布局的跨包引用由 [CodecAtom](codec-atoms.md) 处理。
- `Target` 默认是 `Asset`；蓝图生成类的默认对象用 `CDO`。其他对象按**执行顺序**先绑定再引用，例如先 `Widget`，再 `Slot { Widget = Title }`，最后 `Set { Target = Placement, Field = ZOrder, Value = 7 }`。
- 最多 4,096 个顶层声明，步骤展开深度上限 32。步骤和组不能重复执行；常量可多处引用。未使用的声明、重复名字、循环、无效绑定、未知字段或步骤均拒绝。步骤表示最终必须成立的条件，不要用相互覆盖的步骤表达中间状态。

## 两条执行路径的区别

| 操作 | `apply-offline`：直接写字节 | `plan` + `VerySLApply`：由编辑器执行 |
|---|---|---|
| 包与对象 | 已有、带版本、未烘焙、单文件 `.uasset`；摘要包名、公开主导出和类必须匹配。不能增加导出 | 可新建非抽象 DataAsset 派生类、物理材质、数据表、字符串表、普通 Actor 蓝图、Widget 蓝图、材质和材质实例 |
| `Set`、`Reference`、`Subobject` | 现有可编码属性、部分结构、受限标量集合和已有子对象。反射可补部分缺失标签；改强引用需反射，换目标另需[挂载和导入校验](offline-imports.md) | 通过可编辑反射字段赋值，检查目标与类型，支持受限子对象创建 |
| `Row`、`RemoveRow` | 单独成批。已有行可只改部分列；新行需提供原表已见模板的全部列。接受受支持标量和该列已见的枚举值，未知列拒绝 | 按行结构解释值，可新增、修改和删除行 |
| `StringEntry`、`RemoveString` | 按实际版本选择布局；不支持备注的版本拒绝 `Notes`。删键同步删除元数据 | 用字符串表接口操作正文和备注 |
| `Variable`、`Component`、`Widget`、`Slot` | 核对已有变量类型、改已序列化的 CDO 默认值，定位已有组件模板、控件树及插槽 | 可新建或匹配这些对象；编译蓝图后处理默认值 |
| `Event`、`Call`、`Link`、`Disconnect`、`RemoveNode` | 以 GUID 匹配已有自定义事件和调用，调整坐标、双向增删连线。连线要求同图、兼容且未占用的端点；不创建或删除节点 | 允许创建、移动和删除受支持的节点，连接或断开引脚，调用 UE 蓝图编译器 |
| `Expression`、`Connect`、`Reconnect` | 匹配并移动已有表达式；`Connect` 只核对，`Reconnect` 可改变部分已有输入的来源或通道 | 可创建受支持的表达式、接线及改接 |
| `Parent`、`Parameter` | 核对材质实例父对象，只改已有全局标量及向量覆盖 | 检查父链及参数类型，支持标量、向量和纹理覆盖 |
| `NativeSet` | 精确匹配类、布局、版本和显式可写字段，可按路径改一个子值 | 不支持，改用等价领域步骤核验 |

`Set` 的数组和集合用列表，Map 用 `[[key, value], ...]`；`Index` 从零开始，静态数组需要对应的反射声明。离线集合扩缩不支持非空删除记录；新增名称限支持的 ASCII 拼写，保留 UE 编号后缀语义。`NativeSet` 使用原生布局的值表示，Map 则是 `[{ key = ..., val = ... }]`。不要混用两种格式。

材质改接示例：`Swap : Reconnect { From = Color, Input = Roughness, Output = R, Previous = Scalar }`。先用 `Expression` 绑定源。离线改接的前后来源限标量和向量参数表达式，只接受已核对的 522/1018 内联输入，检查旧来源、`PreviousOutput`、通道掩码和环。换来源时，同一目标的另一个输入必须已引用新来源；同源换通道不需要额外依赖。不会清理旧依赖。

## 写入与发布边界

- 离线改写不接收 `--new`、`.umap` 或分离侧车；输出必须是另一个尚不存在的 `.uasset`，不能位于对象库内。输出文件名不改变包的内部身份。[归档与还原](baseline.md)可以保存多文件基线，但不会收集整个引用图。
- 先校验布局、基线和导入导出身份，再按步骤改写和复读，数据表使用专用批量校验。需要反射时传 `--bootstrap` 加载匹配的 [v4 快照](bootstrap.md)。未知的绝对偏移会阻止重排；[已验证载荷的重定位](verified-bulk.md)必须显式开启，不能替换源图。
- 字符串表或 Base FText 的 `Source` 变化时，置 `PKG_RequiresLocalizationGather` 并清零旧采集缓存的计数和偏移。旧缓存字节没有物理擦除。使用前请在匹配 UE 里重采文本、重编译蓝图或刷新材质，并按需重存。离线过程不生成蓝图字节码、着色器、缩略图或全部注册表及派生数据。
- 编辑器脚本不带 `--offline` 时才用 UE 暂存并重载；默认不改 `Content`。只有 `--publish` 才安装暂存结果、备份已有原件并在新进程复核；复核失败且目标未被其他写入者改变时回滚。`--offline` 与 `--publish` 互斥。日志和备份在 `Saved/VerySL/Runs/<id>/`，候选和清单在 `Saved/VerySL/Stages/<id>/`。`Saved/VerySL/apply.lock` 仅约束同一脚本。使用可信的计划、布局及工程副本，保证单写者；不提供掉电恢复或跨包事务。

## API 与验证

宿主调用 [compile_apply_plan](../include/vsl/ext/ue_asset/apply_plan.hpp) 后将同一份基线和计划传给 [apply_offline](../include/vsl/ext/ue_asset/offline_apply.hpp)。`OfflineOptions` 提供读取选项、布局注册表和依赖字节读取回调。编辑器与离线计划编译器共用[领域步骤字段表](../../Source/VerySLEditor/Private/VerySLApplySteps.inl)。

```sh
ctest --test-dir build -C Release -R 'vsl_(ext_ue_asset_(offline|codec_runtime|table_codec|verified_bulk)|ue_(apply|baseline))' --output-on-failure
python3 -B ue/VerySL/tools/tests/test_editor_apply.py "$tool" "$UE_CMD" "$BUILT_PLUGIN" --bootstrap "$BUNDLE" --vsl build/vsl
```

第二条在新建临时工程中使用已编译插件目录和匹配快照。UE 5.8.4 测试创建 8 个包，分别验收材质、物理材质、材质实例、蓝图、Widget 蓝图、两种字符串表修改和数据表，共 7 类 8 组离线结果。这与[字段补丁及重存测试](offline-coverage.md)的范围不同，不能把类数直接相加。

另按字节比较文本与二进制计划、文件与归档基线、原生路径与整字段替换的结果。蓝图断线再连接应与直接保留连线的编辑结果一致；对已改好的字符串表再次应用同一 `NativeSet` 不应改变字节。非法操作不得生成候选文件或覆盖已有输出。

也可通过 [CMake](../../tools/CMakeLists.txt) 设置 `VSL_UE_EDITOR_CMD` 启用编辑器往返测试，搭配 `VSL_UE_BUILT_PLUGIN` 启用计划测试，配齐 `VSL_UE_EDITOR_BOOTSTRAP` 和 `VSL_UE_VERIFIED_TEXTURE` 启用纹理测试。默认单元测试不依赖 UE 安装。
