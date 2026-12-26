# C 与 C++ 接口地图

选择接口时先看要交付什么。只需要读取打好的包，不必把编辑、仓库和在线复制带进宿主。需要完整示例可从[使用场景](use-cases.md)或[纯 C 构建与重开](../examples/sdk/deliver.c)开始。

| 要做的事 | 接入入口 | CMake 目标 |
|---|---|---|
| 解析、编辑、多文档校验、发布或生成交付包 | C11 函数表，或在 C++ 中使用[薄封装](../src/c_api/include/vsl/vsl.hpp) | `verySL::vsl_c` 或 `verySL::vsl_c_shared` |
| 从 VSLA 取出文档，按命名类型或单文档原型校验、补值、绑定配置并切换版本 | 同一函数表入口，仅 1、2、15、18、20、21、22、24、25；命名类型用 `delivery.schema`，不调用 `compile_named` | `verySL::vsl_offline` |
| 按文件或 VSPK 成员读取已烘焙的 VSLB、VSLC | [只读文件 API](../src/runtime/include/vsl/runtime/runtime.h) | `verySL::runtime` |
| 在同一 C++ 工程中直接操作模型、编解码或语义分析 | 下文的原生 C++20 头文件 | 按需链接 `verySL::vsl_model`、`verySL::vsl_text`、`verySL::vsl_wire` 等 |
| 跨进程传递增量、恢复副本或分页订阅 | [独立在线接口](#独立接口族) | 单独启用对应目标，不通过 `vsl_get_api` 获取 |

## 安装后接入

完整安装用 `find_package(verySL CONFIG REQUIRED)`。例如，C 源文件使用静态库时也要让构建系统能链接 C++ 运行库：

```cmake
cmake_minimum_required(VERSION 3.21)
project(reader LANGUAGES C CXX)
find_package(verySL CONFIG REQUIRED)
add_executable(reader reader.c)
target_compile_features(reader PRIVATE c_std_11)
target_link_libraries(reader PRIVATE verySL::vsl_c)
```

只消费离线子集时，把上面的查包语句改为 `find_package(verySL CONFIG REQUIRED COMPONENTS Offline)`，链接目标改为 `verySL::vsl_offline`。完整库和离线库提供同名入口，同一程序只选一个。`VSL_RUNTIME_ONLY=ON` 构建的是另一种精简文件读取 SDK，不提供这组函数表。C++ 消费者用 `cxx_std_20`；需要跨语言或跨动态库边界时，保持传递 C 句柄和切片，不传递标准库容器或异常。

下面是一份可作为 `reader.c` 的最小查表程序，完整库和离线库都可使用。表存放在调用方，不用释放。

```c
#include <vsl/vsl_document.h>

int main(void) {
    vsl_document_api doc = {0};
    vsl_status s = vsl_get_api(VSL_API_MAJOR, VSL_MODULE_DOCUMENT, sizeof doc, &doc);
    if (s != VSL_STATUS_OK) return 1;
    vsl_context* ctx = NULL;
    if (doc.context_create(NULL, &ctx) != VSL_STATUS_OK) return 2;
    doc.context_release(ctx);
    return 0;
}
```

- 每个模块独立查表。`ABI_MISMATCH` 表示主版本不符，`UNSUPPORTED` 表示此库不提供该模块，`BUFFER_TOO_SMALL` 表示输出空间不足。不要在失败后调用表中函数。
- `vsl_string` / `vsl_bytes` 的长度按字节计，不要求尾零。借用切片不能自行释放；要跨越所属句柄的寿命，先复制。带 `struct_size` 的选项先清零，再填写实际结构大小。
- 一个成功交出的拥有型引用对应一次释放；额外 `retain` 也要配对。不要用 `free`、`delete` 或其他版本的释放函数。错误路径也要检查诊断缓冲、报告和发布结果。
- 下表左列链接 C 头，右列链接原生 C++ 接口，表示相关能力而非可互换的句柄。标为“用表”的功能，在 C++ 中也应调用同一张表以保留其契约。

## C++ 调用同一套 C 接口

[vsl.hpp](../src/c_api/include/vsl/vsl.hpp) 是仅头文件的适配层。下面的程序不用异常，不依赖原生模型布局，完整库或离线库均可运行。将前面工程的源文件换为 `reader.cpp`，编译特性换为 `cxx_std_20`。

```cpp
#include <vsl/vsl.hpp>

int main() {
    using namespace vsl::sdk;
    vsl_document_api docs{};
    if (load(docs)) return 1;
    owner ctx(docs.context_release);
    owner doc(docs.release);
    const auto input = text("Config { Limit = 16 }\n");
    if (docs.context_create(nullptr, ctx.put()) ||
        docs.parse(ctx.get(), &input, doc.put(), nullptr)) return 2;
    const auto path = text("/Config/Limit");
    vsl_entry_id id{};
    vsl_entry_info info{};
    if (docs.find(doc.get(), &path, &id) || docs.read(doc.get(), id, &info)) return 3;
    return info.value_kind != VSL_VALUE_INT || info.int_value != 16;
}
```

| 写法 | 含义与注意事项 |
|---|---|
| `load(docs)` | 从表类型推导编号和长度，返回 `vsl_status`。先检查成功，再构造依赖表中释放函数的对象。 |
| `owner doc(docs.release)` | 用匹配的释放函数管理一个引用，只能移动。析构或 `reset()` 自动释放；不得早于对象卸载动态库。 |
| `doc.get()` / `doc.put()` | 前者借用输入，后者**先释放旧值**再返回输出地址。更新需要回退时，另建临时 `owner`，成功后再移动赋值。不要把同一个对象的 `get()` 和 `put()` 传给一次调用。 |
| `owner report(schema.report_release, diag.report)` | 接管已交出的拥有型指针，不增加引用。`release()` 反向移交责任，不执行释放。不能直接接管借用指针。 |
| `text(s)` / `view(slice)` | 在 `std::string_view` 与 `vsl_string` 间零复制转换，保留长度，不延长源存储寿命。不要保存来自临时字符串的视图。 |

## 单文档：先读取，再决定是否物化

| 模块 | 主要操作与结果边界 | 原生 C++ 对照 |
|---|---|---|
| 1 [Base](../src/c_api/include/vsl/vsl_base.h) | `status_name` 解释状态；`buffer_copy` 生成拥有型缓冲，`buffer_view` 借用，`buffer_release` 释放。 | 用表管理 ABI 缓冲；`std::span` 只能表示借用。 |
| 2 [Document](../src/c_api/include/vsl/vsl_document.h) | `parse` 生成模型，`open_view` 保留缓冲，`open_external` 仅成功时接管租约。`find` 需要索引；无索引用 `child_at`、`read`。`read_many` 成功后还要看每行状态。文档用 `release`，错误缓冲用 Base 释放。 | [parse_text](../src/codec/text/include/vsl/text/parser.hpp)、[ModelView](../src/codec/wire/include/vsl/wire/model_view.hpp)、[VslbView](../src/codec/wire/include/vsl/wire/vslb.hpp)；视图依赖源数据。 |
| 3 [Codec](../src/c_api/include/vsl/vsl_edit.h) | `decode` 从 VSLB 建模，`materialize` 把视图转成可供编辑的独立文档；`encode`、`print` 只接受模型，输出 Base 缓冲。 | [wire::encode / decode](../src/codec/wire/include/vsl/wire/vslb.hpp)、[text::print_model](../src/codec/text/include/vsl/text/printer.hpp)。 |
| 4 [Metadata](../src/c_api/include/vsl/vsl_edit.h) | `mount_at` 借用直接挂载名；`expand` 为模型生成独立展开文档。跨文档引用用 14。 | [Model::expanded_mounts / materialize_metadata](../src/model/include/vsl/model/arena.hpp)；后者修改当前模型。 |
| 5 [Builder](../src/c_api/include/vsl/vsl_edit.h) | `begin` 从空白或模型创建编辑器，`append`、`insert`、`erase`、`set_scalar` 修改，`freeze` 产生独立文档。编辑 ID 不能当成冻结后的 Entry ID；两者分别释放。 | [Model](../src/model/include/vsl/model/arena.hpp) 提供底层构造与 `compact`，直接编辑时自行维护模型约束。 |
| 6 [Patch](../src/c_api/include/vsl/vsl_edit.h) | `diff` 生成补丁缓冲，`apply` 生成新文档，`invert` 生成逆补丁缓冲。保留基线和格式，不要把补丁当完整文档。 | [diff_models / apply_patch / invert_patch](../src/model/include/vsl/model/diff.hpp) 操作内存补丁；传输前再[编码](../src/codec/wire/include/vsl/wire/vslb.hpp)。 |

如果只想在 C++ 工具里把文本转成二进制，可以直接链接 `verySL::vsl_text` 和 `verySL::vsl_wire`，不必先构造 ABI 句柄：

```cpp
#include <vsl/text/parser.hpp>
#include <vsl/wire/vslb.hpp>

int main() {
    auto parsed = vsl::text::parse_text("Settings { RefreshMs = 250 }\n");
    if (parsed.diags.has_errors()) return 1;
    const auto bytes = vsl::wire::encode(parsed.model);
    return bytes.empty() ? 2 : 0;
}
```

## 仓库和快照：把版本、文件和逻辑名称分开

| 模块 | 主要操作与结果边界 | 原生 C++ 对照 |
|---|---|---|
| 7 [Repository](../src/c_api/include/vsl/vsl_repository.h) | `open` 后查 `capabilities`，`resolve` 固定版本，`read` 得到 Blob，`list` 得到游标。`next` 返回 `OK` 且 `available=0` 才是结束。分别用 `blob_release`、`cursor_release`、`revision_release`、`close`、`registry_release`。 | [IVersionStore / VersionStoreRegistry](../src/vcs/include/vsl/vcs/version_store.hpp)；跨语言回调用表，不能抛异常。 |
| 8 [Transaction](../src/c_api/include/vsl/vsl_transaction.h) | `begin` 指定预期版本，`put`、`move`、`remove` 后 `commit`。同时检查状态与提交结果；冲突时先重读，结果切片在事务 `release` 前有效。 | [IVersionStore::commit](../src/vcs/include/vsl/vcs/version_store.hpp) 是提交请求，不是同一套事务回调。 |
| 9 [Publish](../src/c_api/include/vsl/vsl_publish.h) | `remote_head` 查询，`publish` 只发布指定版本。区分本地提交与远端确认；结果未知时先核对远端。即使失败也要释放非空 `remote_tip` 缓冲。 | 用表；本地 `commit` 不能代替远端确认。 |
| 10 [Snapshot](../src/c_api/include/vsl/vsl_snapshot.h) | `create` 固定有序挂载；`lookup` 查虚拟键，`read` 的 Blob 用 7 释放。`manifest` 生成缓冲，`replay` 还需要对应仓库；清单不是文件正文。 | [MountedVfs](../src/vcs/include/vsl/vcs/vfs.hpp) 做挂载路由；需要相同清单和重放规则时用表。 |
| 11 [Package](../src/c_api/include/vsl/vsl_package.h) | `create` 显式选择快照中的文件，`find`、`resolve` 查声明；`at` 返回的路径借用包，文档独立释放。包映射不随快照清单保存。 | [sema::Workspace](../src/sema/include/vsl/sema/sema.hpp) 适合语义分析，不替代固定包输入。 |
| 12 [Workspace](../src/c_api/include/vsl/vsl_workspace.h) | `put`、`remove` 在私有层修改，`reset` 撤销该键覆盖，`freeze` 生成新快照和覆盖包缓冲。分别用 10 和 1 释放；不会提交仓库。 | 用表；语义工作区与文件覆盖层不是同一概念。 |

例如，`settings.vsl` 是快照或产物中的文件键，`/config` 是包名，`/config/Settings/RefreshMs` 是文档逻辑地址。先取文件再查地址；不要把宿主磁盘路径拼到逻辑地址前。

## 引用、类型和组合：区分执行成功与内容合格

| 模块 | 主要操作与结果边界 | 原生 C++ 对照 |
|---|---|---|
| 13 [Link](../src/c_api/include/vsl/vsl_link.h) | `scan` 扫描所选引用角色，`count` 再查错误数，`at` 看具体绑定。`document` 取出的文档独立释放，结果集用 `release`。 | [LocalResolver](../src/sema/include/vsl/sema/resolve.hpp) 负责局部解析；包级绑定用表。 |
| 14 [Package Metadata](../src/c_api/include/vsl/vsl_package_metadata.h) | `validate` 检查跨文件挂载引用和循环；`expand` 按输入下标生成独立文档，失败看诊断。 | 单模型有 [Model::materialize_metadata](../src/model/include/vsl/model/arena.hpp)，跨文档解析用表。 |
| 15 [Schema](../src/c_api/include/vsl/vsl_schema.h) | `compile` 接受标量原型；`field` 查直接字段，`hashes` 分开返回布局和默认内容。`check` 成功不代表合格，仍须 `count`、`at`。用 `report_release` 和 `release` 分别释放。 | [compose::Schema](../src/compose/include/vsl/compose/schema.hpp) 提供标量字典，需保留基线视图；独立诊断用表。 |
| 16 [Compose](../src/c_api/include/vsl/vsl_compose.h) | `run` 从弱到强组合，`sparse` 求稀疏覆盖；输出用 Document 释放。规则不通过可返回 `TYPE` 和诊断报告，报告用 15 释放。 | [compose_models / compute_sparse_over](../src/compose/include/vsl/compose/composer.hpp)；需要一致的规则检查时用表。 |
| 17 [Temporal](../src/c_api/include/vsl/vsl_temporal.h) | `ingest` 登记宿主版本键和父关系，`stats` 查未解析数，`lookup` 查 UID，`neighbor` 查依赖，`compare` 生成文档影响报告。报告用 `impact_release`，历史用 `release`。 | [TemporalIndex](../src/vcs/include/vsl/vcs/temporal.hpp) 提供历史索引，包级反向影响按表定义。 |
| 22 [Shape](../src/c_api/include/vsl/vsl_schema.h) | `compile` 支持对象和同类列表，结果仍交 15 检查与释放；列表原型只写一个匿名样本，`describe` 用 `*` 进入元素，错误路径则使用实际下标。 | 用表；原生标量字典不能代替递归检查。 |
| 23 [Named](../src/c_api/include/vsl/vsl_named.h) | `compile` 从固定包选一个对象根，按 Link 解析命名字段与列表元素，产出独立 Schema；诊断按输入下标和条目定位。 | `vsl::sdk::load` 获取 `vsl_named_api`。 |
| 24 [Policy](../src/c_api/include/vsl/vsl_policy.h) | `compile`、`compile_named` 启用字段策略，`field` 查可选性与默认值，`apply` 在独立文档补齐缺失标量。 | 用 `vsl_policy_api`；原型用 Schema 释放，补值结果用 Document 释放。 |

## 离线交付与本地热更新

| 模块 | 主要操作与结果边界 | 原生 C++ 对照 |
|---|---|---|
| 18 [Artifact](../src/c_api/include/vsl/vsl_artifact.h) | `open` 验证 VSLA，`find` 或 `at` 取得独立文档引用；`at` 的路径只借用到产物释放。`compatible(基线, 候选)` 检查导出结构，不保证语义相同。 | 用表；[PackView](../src/codec/wire/include/vsl/wire/pack_view.hpp) 读的是 VSPK，不是 VSLA。 |
| 19 [Artifact Build](../src/c_api/include/vsl/vsl_artifact.h) | 完整库的 `build` 将固定包导出为 Base 缓冲。先通过默认引用和元信息检查；若需要原型约束，另做 15 或 22 校验。 | 用表；[build_pack](../src/vcs/include/vsl/vcs/artifact.hpp) 不能生成相同的交付格式。 |
| 20 [Host](../src/c_api/include/vsl/vsl_host.h) | `bind` 按槽号和地址绑定标量、对象或列表；无索引返回 `UNSUPPORTED`。`read` 返回的字符串借用帧，`document` 返回可遍历子树的独立文档引用。帧用 `host.release`。 | 用表；[ExtensionHost](../src/host/include/vsl/host/host.hpp) 面向编译扩展，不是字段绑定器。 |
| 21 [Live](../src/c_api/include/vsl/vsl_host.h) | `create` 建通道，`update` 按预期代次切换，过期为 `CONFLICT`。每个 `subscribe` 独立 `poll`，无新代为 `NOT_FOUND`；帧用 20 释放，订阅用 `unsubscribe`，通道用 `release`。 | 用表；[LivePatchSession](../src/live/include/vsl/live/live_patch.hpp) 传递补丁，和订阅本地整帧不同。 |
| 25 [Delivery](../src/c_api/include/vsl/vsl_delivery.h) | `info` 查询根包名、类型名、声明总数与两种摘要；字符串借用产物。`schema` 取得独立引用，用 `schema.release`。旧产物返回 `NOT_FOUND`。 | `vsl::sdk::load` 取 `vsl_delivery_api`，用 `owner` 持有 Schema；[离线示例](../examples/sdk/read_types.cpp)。 |
| 26 [Delivery Build](../src/c_api/include/vsl/vsl_delivery.h) | `build` 从数据包、类型包和指定命名根生成 VSLA0002。诊断指向类型包的输入下标和条目；成功结果用 `base.buffer_release`。仅完整库。 | `vsl::sdk::load` 取 `vsl_delivery_build_api`；[C11 打包示例](../examples/sdk/pack_types.c)。 |

## 独立接口族

以下接口有自己的句柄、状态和释放约定，没有模块编号。不要把旧版模型、复制副本或文件读取句柄强转成 `vsl_document*`。

- [旧版 C ABI](../src/c_api/include/vsl/vsl_c.h) 与完整库一同提供。已有程序可继续使用 `VslModel`、`VslView`、补丁和编译接口。`VslView` 打开期间由调用方保活输入，`VslOwnedBuf` 用 `vsl_free_buf` 释放。新程序建议按上面的模块查表。
- [只读文件接口](../src/runtime/include/vsl/runtime/runtime.h) 用 `vsl_runtime_open` 打开文件或包成员，查地址、条目数或命令数。`vsl_runtime_bytes` 借用的数据只活到 `vsl_runtime_close`。
- 下列[在线接口](online/online.md)需要在构建库时启用 `VSL_BUILD_LIVE_C=ON`，不是链接完整 C 库就会自动获得。表中目标均加前缀 `verySL::`，额外开关也在构建库时开启。

| C 头与目标 | 用途与额外开关 | 原生 C++ |
|---|---|---|
| [vsl_live_c.h](../src/live_c/include/vsl/vsl_live_c.h) · `vsl_live_c` | 发布增量、接收副本、同步恢复 | [Publisher / Replica](../src/live/include/vsl/live/sync.hpp) |
| [vsl_blob_c.h](../src/blob_c/include/vsl/vsl_blob_c.h) · `vsl_blob_c` | 大正文分块与按需读取 | [ByteView](../src/blob/include/vsl/blob/blob.hpp)、[Receiver](../src/blob/include/vsl/blob/receiver.hpp) |
| [vsl_window_c.h](../src/window_c/include/vsl/vsl_window_c.h) · `vsl_window_c` | 有序集合分页与订阅；`VSL_BUILD_WINDOW`，持久缓存另加 `VSL_BUILD_STORAGE` | [Timeline / Window](../src/window/include/vsl/window/window.hpp) · [policy_bridge.hpp](../src/window/include/vsl/window/policy_bridge.hpp) |
| [vsl_storage_c.h](../src/storage_c/include/vsl/vsl_storage_c.h) · `vsl_storage_c` | 副本持久化与重启恢复；`VSL_BUILD_STORAGE` | [PersistentReplica](../src/storage/include/vsl/storage/persistent.hpp) |
| [vsl_prediction_c.h](../src/prediction_c/include/vsl/vsl_prediction_c.h) · `vsl_prediction_c` | 在权威结果返回前预览字段变化；`VSL_BUILD_PREDICTION` | [Predictions](../src/prediction/include/vsl/live/predictions.hpp) |

## 内核图查询、不变量与 Schema 导出（C++ / CLI）

| 能力 | C++ 头文件 | CLI 入口 |
|---|---|---|
| 通用图查询 / 反向引用 / 环检测 | [relation_index.hpp](../src/model/include/vsl/model/relation_index.hpp) | `vsl refs [--reverse] [--closure] [--cycles] [--meta TAG] [--path P] FILE` |
| 跨字段 / 跨对象不变量检查 | [invariant.hpp](../src/sema/include/vsl/sema/invariant.hpp) | `vsl check [--no-dangling-refs] FILE...` |
| JSON Schema Draft 2020-12 导出 | [json_schema.hpp](../src/sema/include/vsl/sema/json_schema.hpp) | `vsl schema [--title T] [--out FILE] FILE` |
| 同步策略与因果水位线桥接 | [sync_policy.hpp](../src/live/include/vsl/live/sync_policy.hpp) · [policy_bridge.hpp](../src/window/include/vsl/window/policy_bridge.hpp) | 头文件直用（零额外依赖） |
