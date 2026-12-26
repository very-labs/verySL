# 从任务选择接口

从[快速构建](../README.md#先跑三个示例)开始。前三个场景都有独立程序，默认不读写磁盘或使用网络。后面的流程链接到可运行的接口测试，便于检查错误路径。函数签名、原生 C++ 对照与资源释放见[接口地图](api-guide.md)。

## 1. 将多份配置交付给只读进程

**目标**：构建端使用两份源文档，读取端拿到一个自包含的二进制产物，不依赖构建目录。

[C11 示例](../examples/sdk/deliver.c) 在空 Snapshot 上创建 Workspace，写入两份文档：

```vsl
package /config
Settings { RefreshMs = 250 }
```

```vsl
package /config
Active = Settings
```

1. `workspace.freeze` 产生固定快照和覆盖层缓冲。后续编辑不改变该快照。覆盖层缓冲不是最后交付给读取端的产物。
2. `package.create` 明确列出两个文件键、逻辑包名和格式。`artifact_build.build` 检查引用并导出 VSLA。需要额外类型约束时先执行场景 2 的检查。
3. `artifact.open` 重开产物，`artifact.find` 用文件键 `settings.vsl` 取文档。`document.find` 再用逻辑地址 `/config/Settings/RefreshMs` 查条目，`read` 读取整数。这里直接查定义，不对 `Active` 隐式求值。

**验收**：程序输出 `documents=2 RefreshMs=250`。把第二份文档的引用改成不存在的声明，构建阶段应拒绝交付。拆成两个进程时，传输缓冲中的字节，不传递句柄；读取端可只链接 `verySL::vsl_offline`。若要换包，先执行 `compatible(基线, 候选)`，再检查实际使用的字段值；结构兼容不等于业务值有效。

## 2. 在发布前拒绝错误的局部覆盖

**目标**：公共配置提供 `Limit`，环境层只改队列列表。校验最终结果，而不是因为覆盖层没写 `Limit` 就提前拒绝。

[C++ 示例](../examples/sdk/validate.cpp) 用 `shape.compile` 编译以下原型。列表中的一个匿名样本声明元素类型，不要求实例恰有一个元素。将基础层和覆盖层从弱到强交给 `compose.run`，规则把实例根 `Config` 关联到类型 `Settings`。

```vsl
Settings {
    Limit = 0
    Queues = [{ Size = 0 }]
}
```

| 输入 | 处理结果 |
|---|---|
| 基础层 `Limit = 16`，覆盖层仅提供 `Queues` | 根对象合并，保留 `Limit`，列表整体替换 |
| 第二项 `Size = 2.5` | 需要整数，返回 `TYPE`，结果文档为空，错误定位 `/Queues/1/Size` |
| 第二项改为 `Size = 2` | 应得到新文档；示例专测拒绝路径，若改为成功用例也要改预期状态并读取 `result` |

**验收**：输出 `rejected: /Queues/1/Size`。这是诊断路径，不是文档地址 `/Config/Queues/#1/Size`。`schema.check` 单独调用时还要检查报告条数；`compose.run` 返回错误时也要释放非空报告。

## 3. 配置热更新失败时，保留正在使用的值

**目标**：读取线程已经拿到旧帧。写入方先交来一个类型错误的值，再交来一个合法值，不能让读取方看到半次更新。

[C++ 示例](../examples/sdk/reload.cpp) 将 `/Config/Limit` 绑定到整数槽 `7`。首次订阅取得第 1 代，值为 16。提交字符串时返回 `TYPE`，代次不变。以同一预期代提交整数 32，订阅者拉到第 2 代，旧帧仍可读到 16。

**验收**：输出 `generation 2: 16 -> 32`。生产接入时，`CONFLICT` 表示已有其他写入，先读取最新状态再决定是否重试。`poll` 返回 `NOT_FOUND` 表示没有新代，不是字段丢失。订阅提供净变化，不保存所有中间事件；需要跨进程复制或断线恢复请看[在线接口](online/online.md)。

## 4. 编辑器：预览、撤销与保存

1. 保留原始文档作为基线。若打开的是二进制视图，先 `codec.materialize`，再用 `builder.begin` 创建编辑器。
2. `set_scalar` 修改字段，`freeze` 生成新文档。重新按地址或父子关系定位字段，不沿用编辑器 ID。
3. `patch.diff` 记录基线到新文档的变化，`invert` 生成反向补丁。对新文档 `apply` 逆补丁，核对结构恢复。若需要恢复原始注释与排版，另存原始字节。

**检查**：[编辑与补丁用例](../tests/c/test_edit.c)；只需要从基础配置派生一个可读覆盖文件时，优先考虑 `Compose.sparse`，不要把补丁字节当作覆盖文档。

## 5. 增量检查：哪些文件需要重新验证？

将变更前后的快照分别建包，用 Link 检查未解析引用，用 Package Metadata 验证挂载引用。按父版本在前的顺序调用 `temporal.ingest`，由调用者提供版本键和父关系。`compare` 区分直接变化和反向依赖影响，`neighbor` 可解释某个文档为何入选。

**检查**：[版本与依赖测试](../tests/c/test_temporal.c)。未解析引用不形成可靠依赖边；若存在未解析项，不能仅凭影响列表跳过其他验证。历史索引驻留内存，不替代持久版本库。

## 6. 离线编辑后，恢复连接再发布

先查询仓库能力，固定基线，再提交本地事务。若本地版本已生成，记录其精确版本键。恢复连接后通过发布句柄确认远端状态，必要时只发布已提交的版本。回执不明确时先核对远端，不要再次创建本地提交；发生分歧时交由调用者决定如何合并。

**检查**：[事务与发布测试](../tests/c/test_repository.c)。本地提交成功、推送已尝试、远端已确认是三个不同结果。即使返回错误，发布结果中的非空 `remote_tip` 仍需交给 Base 释放。

## 带类型的离线交付

**目标**：构建机可以访问类型库，运行机只拿到一个 VSLA 文件。两个进程不共享句柄、工作区或仓库。运行机要校验所有备用队列，保留显式配置并填入缺省的限额。

在已按 README 配置的构建目录中执行：

```sh
cmake --build build/start --config Release --target sdk_pack_types sdk_read_types
ctest --test-dir build/start -C Release -R '^sdk_read_types$' -V
```

CTest 先运行 [C11 打包程序](../examples/sdk/pack_types.c)，再启动只链接 `verySL::vsl_offline` 的 [C++20 读取程序](../examples/sdk/read_types.cpp)。手动拆分时，两个程序各接收一个文件路径参数，前者写入、后者读取。仅传输该文件。

| 数据或声明 | 作用 |
|---|---|
| `/app/Config` | 实例。主队列没有限额，备用队列第一项显式为 20，第二项缺省。 |
| `/contracts/Service` | 根类型。用 `using /common` 引入 `Queue`，`Primary : Queue` 和 `Backups : [Queue]` 复用同一声明。 |
| `/common/Queue` | `Budget : Capacity` 引用同包另一个文档的类型，`Note` 可选。 |
| `/common/Capacity` | `#[Default, Range{ min = 1, max = 64 }] Limit = 16`。 |
| `/labels/Queue` | 与前一个 `Queue` 同名；`Label : /labels/Queue` 使用绝对名称，补入字符串 `Name = "local"`。 |

构建时，`packages.create` 从同一快照分别选出一份实例文档和四份类型文档。`delivery.build` 的类型参数是 `/contracts` 和 `Service`。产物包含一份普通文档和四个声明；没有引用到的 `Unused` 不会随类型区交付。

读取时先核对 `delivery.info`，再取得 `delivery.schema` 和实例文档。示例在校验前释放了产物。`schema.check` 返回成功只表示检查已执行，还要看报告条数。没有问题才调用 `policy.apply`，在新文档中重新查找地址。预期输出：

```text
/app/Config/Backups/#1/Budget/Limit = 16
```

**失败路径**：把第一项的 20 改成 65，构建仍能交付类型，而离线校验会报告 `/Backups/0/Budget/Limit` 超出范围。`apply` 返回 `TYPE`，不会把 65 改成默认值或交出部分结果。反之，漏选 `Capacity` 的源文档会在构建阶段返回 `NOT_FOUND`。见[离线错误测试](../tests/cpp/test_delivery.cpp)。
