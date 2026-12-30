# 离线准备对象引用与软路径

准备依赖和给字段赋值是两个操作。若目标已能用原包的索引或路径表示，先考虑[直接改值](offline-path-writes.md)。若目标缺失，按下表选入口；不要把中间包当成已改资产。

| 需求 | 入口 | 返回结果 |
|---|---|---|
| 用同类目标替换受支持的材质引用 | `ensure_ue_uasset_import`，或计划的 `Reference` | 复用或追加导入，返回负索引 |
| 从声明或真实独立包准备新对象 | `prepare_ue_reference_import` | 新导入索引及 `PackageImportReceipt` |
| 为现有反射槽准备新的软资产路径 | `prepare_ue_soft_asset_path` | 新软路径表及 `PackageSoftPathReceipt`，不增加硬依赖 |
| 需要包内所有权、模板或持久子对象 | [局部导出接口](../include/vsl/ext/ue_asset/local_export.hpp) | 对应领域的准备结果及 `LocalExportReceipt` |

## 材质计划使用的窄接口

`ensure_ue_uasset_import` 只准备包表。调用方传入源文件、零基导出序号、属性中当前的负 `FPackageIndex`、完整目标对象路径和目标包字节。成功后重新读取返回的包，再把选中属性改成返回的负索引并执行导出写回。两步都成功后才能发布结果；中间包仍保留旧属性值。失败不修改两个输出参数。

例如，把 `/Game/Example/M_Example` 的 `PhysMaterial` 从 `/Game/Example/PM_A.PM_A` 指向 `/Game/Example/PM_B.PM_B`。目标必须在独立包中有同名的公开顶层导出，且 `ClassIndex` 经 `Class` 与脚本包解析后完全匹配旧导入的类与模块。不能只提供文件名、类名或替换字符串。调用方负责验证挂载点与实际目标文件的对应关系。

使用[离线计划](asset-plans.md)时由 `Reference` 串联包表和属性改写。将以下计划保存为 `surface.vsl`，`--bootstrap` 提供匹配的可编辑属性声明，`--mount` 提供目标包字节。这里只写一个新的材质包，不修改两个物理材质。

```vsl
package /Game/Example/M_Example
Edit : UEApply { Class = /Script/Engine.Material, Steps = [Surface] }
Surface : Reference { Field = PhysMaterial, Path = /Game/Example/PM_B.PM_B }
```

```sh
"$tool" apply-offline surface.vsl --base "$GAME_CONTENT/Example/M_Example.uasset" \
  --bootstrap "$BUNDLE" --mount "/Game=$GAME_CONTENT" --out "$out/material.uasset"
```

### 材质接口的适用范围

- 源和目标均为 UE 5.8.4 保存的有版本、未烘焙单体编辑器包（UE4 522、UE5 1018）。源为原生 `Material`，可包含 `MaterialEditorOnlyData`、标量与向量参数表达式；只接受已核对的脚本范围和空原生尾部模式。属性必须直接持有旧对象导入。
- 目标路径为 `/Game/` 或 `/Engine/` 下的 ASCII 顶层对象；拒绝编号后缀、大小写冲突、可选导入、外部包别名、私有对象和不明确的类。旧引擎内容若没有可验证的包名或保存版本不匹配，也不接受。
- 源要求连续导出、空载荷尾表且无额外 bulk。拒绝非空 Verse 表、非空导入类型层次、世界分块或预加载数据。未知蓝图和网格原生尾部不在此写入范围内。

### 材质接口的表更新与旧依赖

沿用 UE `SavePackage2.cpp` 的表顺序与 `SavePackageUtilities.cpp` 的依赖区布局。缺少的包与对象记录分别从原模板复制，追加到 ImportMap 末端；现有包或对象可复用，不重排旧索引。选中导出的 DependsMap 行仅补缺失的对象索引。导入位按原包与对象分别继承，与已有 `ImportUsedInGame` 位取或；跨 32 位边界时扩展一个字，保留软包位与额外构建依赖。名称仅供导入使用，不扩大导出引用名称前缀。

UE `PackageDependencyData.cpp` 从所有导入推导硬依赖，游戏位不是删除标志。因此旧包仍可能作为硬依赖出现，即使改写的是最后一处引用。此接口不会推测旧引用已经失效，也不会清理旧边或旧位。若需要精确清理，请在编辑器中重新保存资产。

追加时同步调整摘要、空 Cell 表、缩略图目录内的绝对位置、AssetRegistry 依赖区、导出数据和尾表偏移；名称增加时同步最后一代 `NameCount`。完成后重新验证 SavedHash、导入对象、依赖行、游戏位及所有导出原始字节。`test_offline_imports` 使用独立构造的包覆盖扩表、复用、拒绝路径与通用 NameMap 重定位，不依赖引擎安装。

## 追加可撤销的强引用

传入源包、零基所有者导出、完整目标路径、目标包字节和配置了 `reflection` 的读取选项。此时不要设置字段的 `receipt` 或 `undo`。若必须移动已识别的旧绝对载荷，显式开启[重定位](verified-bulk.md)。

```cpp
PackageImportReceipt dependency;
std::vector<u8> prepared;
i32 index = 0;
if (!prepare_ue_reference_import(source, owner, target_path, target_bytes,
                                 prepared, index, dependency, error, options)) return false;
PackageData next;
if (!read_ue_uasset(prepared, next, error, options)) return false;
```

- 脚本类、结构和有可选成员的枚举必须在对应反射层精确解析，目标包字节为空。资产引用需要真实、可检查的公开目标导出及匹配包名。生成类还核对生成关系与声明，不能把普通蓝图对象当作类。已登记的骨架 `BlendProfile` 可按完整子对象路径引用，前提是源已引用对应骨架；这不是通用子对象导入。指定网格的动画必须与其骨架一致。
- 旧独立资产的摘要有时只写 `None`。对于 UE4 517–520 的 `CurveFloat` 和 522/1006–1007 的 `InputAction`，另查唯一非脚本长包名、唯一公开顶层资产、仅脚本包及类导入、无软包依赖、注册表唯一记录的对象名和版本对应的类名。不能根据文件名认定身份。旧骨架有独立的身份规则。
- 缺失的包导入和对象导入追加在表尾。拒绝重名冲突、可选导入、包别名和已存在的目标导入；后者应直接使用其原索引。不删除原依赖。只为指定导出追加依赖边；有游戏位时用 `ReferenceUse::Game` 或 `ReferenceUse::EditorOnly` 指定新增记录的位。检查版本对应的表宽、位图边界、原导出内容、重定位和完整逆改。通过准备不等于字段允许该类型，也不证明触发器、图拓扑或运行效果正确。

### 摘要没有长包名的蓝图

在 `PackageReadOptions::reflection` 中加载[原生类型和生成类快照](bootstrap.md)。旧包 `summary.folder_name` 仍保留磁盘值 `None`；`PackageData::class_package()` 只在独立确认蓝图身份后提供生成类的所属包。它不是挂载点或任意导出的通用路径推断器。

- 支持有版本的 UE4 513–522（文件版本 −7）和 UE4 522、UE5 1002–1007（文件版本 −8）中已识别的普通蓝图及控件蓝图布局。按版本定位注册表末尾，核对单条蓝图记录或蓝图和生成类两条记录，区分短类名和全路径。要求名称表有唯一、大小写一致的长包名。
- 注册表的生成类、父类和原生父类必须与蓝图标签、类的 `SuperIndex`、公开导出、唯一类默认对象及反射声明一致。原生父类的旧名只有在快照明确记录了完整路径重定向、旧名与新名解析到同一声明时才可用。不能沿普通资产重定向对象猜出生成类。
- 缺少证据时不采用该蓝图的自定义声明。能按原生父类读取继承属性，不等于能把旧蓝图导入为任意生成类。此规则不修改摘要、升级磁盘版本或编译蓝图。

## 追加可撤销的软资产路径

`SoftAssetPath{owner, ordinal, current, target, target_bytes}` 指定零基导出、零基顶层标签、完整旧路径、完整新路径和真实目标包。`prepare_ue_soft_asset_path` 只处理 522/1008–1018 中可完整核实的表布局。必须在原字段中唯一命中 `SoftObjectProperty` 或 `SoftObjectPath` 槽，能按原声明重新编码出原字节。对 1009 的少数 HLOD 和 IK 重定向器字段，单独校验旧软标签与现有对象声明。不开放软类、任意字符串、子对象或歧义槽。

校验目标原生类型、接口、允许及禁止的类和 `ExactClass`。宽泛对象或纯路径结构要求明确的 `AllowedClasses`。缺失必要类型、动态筛选或无法核实的资产标签条件均拒绝。姿态资产与骨骼网格须同骨架，作为父层的 HLOD 目标不得继续指向上级。

追加必要的显示名、软对象路径和软包名，维护引用名称前缀、代计数、相应偏移及存在的 `SavedHash`。保留旧软路径和旧依赖；新软包沿用旧包游戏位，保留无关位和填充。`ImportMap`、硬依赖行与正文不随准备动作改写。

## 正写与撤销顺序

1. 准备后**复读中间包**，从它生成新的字段模型或资产正文。核对目标路径、选中位置、原值与声明，再替换该值。正写字段所需的 `PackageEditReceipt` 与依赖凭据分开。
2. 复读改后包，要求目标实际变化、其余内容符合允许的差异。撤销时先逆改字段，恢复到中间包；如果用过字段凭据，应在逆改时提供它。
3. 对精确还原的中间包调用 `dependency.restore(prepared_again, restored, error)`。多层准备按相反顺序撤销。凭据与操作前后整包摘要绑定，不可跨包、跳过中间步骤或用于编辑器重存后的文件。最终逐字节比较原包。
