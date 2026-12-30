# 旧编辑器包的载荷重定位

`PackageReadOptions::relocate_verified_bulk` 默认为 `false`。名称表增长、导出长度变化或[新增强引用](offline-imports.md)导致本地数据后移时，仅在显式开启后才尝试下述布局。它只移动已验证的旧载荷，不替换源图或网格，不扩大同长改值、外部文件、版本迁移或现代包尾的写入权限。

```cpp
PackageReadOptions options;
options.relocate_verified_bulk = true;
if (!append_ue_uasset_names(source, names, named, indices, error, options)) return false;
if (!read_ue_uasset(named, package, error, options)) return false;
```

继续编辑时从 `named` 复读并生成 `ExportRewrite`，保留新基线中的完整原生尾部（包括旧指针），再次传入 `options`。不要提前修补偏移。失败不发布候选字节或名称索引。

例如，为符合下述条件、未保存 `LODBias` 的纹理副本添加该属性。`name` 为纹理导出名，`bundle` 为匹配的反射快照。省略开关时，受保护的绝对源图偏移会阻止这次扩写。

```sh
"$tool" add-prop "$texture" --export "$name" --prop LODBias --type i32 --value 1 \
  --bootstrap "$bundle" --out "$out/edited.uasset" --relocate-verified-bulk
```

## 允许的布局

要求单文件、有版本、未烘焙、保留编辑器数据、UE4 版本 522、Licensee 版本 0，且没有现代 trailer。版本值指序列化编号，不是引擎发行版。下表是必要条件，不是按版本放行。原包没有现代 `SavedHash` 时仍须核对完整基线摘要。

| Legacy | UE5 | UE5MainStream | 目录条件 |
|---:|---:|---:|---|
| -7 | 0 | 54 | 没有目录字段 |
| -8 | 1002 | 57 或 58 | 偏移为 -1，或完整的第 0 版目录 |
| -8 | 1003 | 58 | 偏移为 -1 |
| -8 | 1004 | 59 | 偏移为 -1 |

1. **导出与身份**。从头部结束处开始按导出表顺序连续排列。校验 `/Script/Engine` 脚本包、类导入、Outer、标签、对象 GUID 和原生描述。独立纹理必须是最后一个导出，只能带各至多一个已识别的 `AssetImportData` 和 `PackageMetaData`。内嵌载荷可以有多个，其他受保护的导出仍须通过各自的重定位检查。
2. **指针**。`Texture2D`、`TextureCube`、`VolumeTexture` 采用完整 64 字节绝对源数据尾部；`StaticMeshDescriptionBulkData`、`SkeletalMeshDescriptionBulkData` 采用完整 76 字节绝对描述。仅在 1004 接受规定的 58 字节空 `TextureRenderTarget2D` 形式。不会在未知二进制中搜索类似地址的整数。
3. **范围**。绝对块按导出顺序连续排列，第一个紧接已验证的相对载荷前缀（例如地形碰撞数据），最后一个紧接包结束标记。不得有洞、重叠或尾随字节。1002 的非空目录必须从最后一个导出结束处延续到 `BulkDataStartOffset`，每个 36 字节条目与对应描述的顺序、标识和原始长度一致。
4. **内容**。检查 `FCompressedBuffer` 大端头、标识、原始与存储长度、头和块表的 CRC32。未压缩的单块另算完整 32 字节 BLAKE3。Oodle、LZ4 检查块数、指数、逐块长度与总长，重定位本身不解压，不证明压缩数据解码正确。

## 重定位与撤销

先验证完整尾部和载荷后缀未变，再更新绝对指针和目录。候选包必须重新解析并复核布局、身份、目标位置和原始载荷字节。逐导出比较时仅对已验证的指针归一化；`comparison_only` 不能用作下一次写入的基线。

个别旧目录与实际描述相差一个固定字节数。所有条目的差必须相同，实际地址处的块必须全部通过检查。差非零时只接受能保存偏差的操作：带 `PackageEditReceipt` 的 `rewrite_ue_uasset_exports`（包括随改值扩名），或带 `PackageImportReceipt` 的 `prepare_ue_reference_import`。单独追加名称不能接收这类包。即使扩名与缩短导出恰好抵消，也要保留原偏差。正写对齐到实际地址；逆写先核实新目录，再恢复原偏差，最后匹配原包摘要。详细顺序见[逐路径写回](offline-path-writes.md)。

## 验证

`test_verified_bulk` 无参数运行合成用例。可追加只读正例路径，再用 `--reject` 分隔明确应被拒绝的绝对偏移样本：

```sh
test_verified_bulk texture.uasset --reject unknown-layout.uasset damaged-header.uasset
```

命令行正例需要符合测试所用的独立纹理布局，并非所有可重定位包都适用。合成用例还覆盖块表校验、导入、空渲染目标、目录偏差与总长不变的逆操作。异常头部、标识、长度、偏移或不匹配的凭据不得发布输出。

[编辑器验证](../../tools/tests/test_editor_roundtrip.py)的 `--mode bulk` 将输入复制到临时工程，先确认默认拒绝，再开启重定位。两个独立 UE 进程分别导出修改前后的源图；要求 PNG 逐字节一致、属性值从 0 变为 1、原件和候选均未重存。

```sh
python3 -B ue/VerySL/tools/tests/test_editor_roundtrip.py "$tool" "$UE_CMD" \
  --mode bulk --texture "$texture" --bootstrap "$bundle"
```
