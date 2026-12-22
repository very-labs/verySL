# 29 · P4：本地 Lore 与纯 C 事务

这是 P4 的本地部分。`VSL_WITH_LORE` 默认关闭，开启时在每个 Registry 中内置 `lore`。SDK 的类型和回调只出现在适配器与专项测试中，宿主仍通过 `vsl_get_api` 取得 [Repository](../src/c_api/include/vsl/vsl_repository.h) 与 [Transaction](../src/c_api/include/vsl/vsl_transaction.h)。两个模块都可以在未安装 Lore 的机器上构建，外部写后端不需要 SDK。

## 构建与部署

使用与[核对记录](lore-provider.md)相同提交的头文件和库。以下两个变量分别指向含 `lore.h` 的目录和原生库文件。`VSL_TEST_LORE` 只打开独立 SDK 探针，不代替产品开关。

```sh
cmake -S . -B build/native -DVSL_WITH_LORE=ON -DVSL_TEST_LORE=ON \
  -DLORE_INCLUDE_DIR="$LORE_INCLUDE_DIR" -DLORE_LIBRARY="$LORE_LIBRARY"
cmake --build build/native --config Release
ctest --test-dir build/native -C Release --output-on-failure
```

安装包不复制 SDK。启用 Lore 的 `find_package(verySL)` 会在消费环境查找 `lore`；不在默认搜索路径时传 `-DLORE_LIBRARY=...`。使用动态库时也要保证运行时能加载它。仓库释放只关闭本仓库的树和存储，不替其他 SDK 使用者调用进程级 `lore_shutdown`。

## 读取范围

- `location=":memory:"` 创建独立空库，每次打开都有新的仓库身份。其他值指向已有 Lore 根目录，不创建、覆盖或切换工作区。空库 HEAD 不存在，首提交需显式使用空基线。
- 只查本地默认分支。默认 HEAD 和 32 字节非零原生版本键都解析为固定树；仓库身份为 16 字节 partition。读旧版本无需修改工作区。非默认分支选择与原生 REF 暂不支持。
- 解析时按目录构建路径索引，内存成本与目录项及路径总量相关，不一次读取所有文件内容。只枚举普通文件，不跟随跨库链接。读取用完整地址和节点长度，检查内容长度和单项、整批状态。单个 Blob 上限为 `UINT32_MAX` 字节。数据读入独立的租约，不承诺存储端零拷贝。

## 最小 C11 写入

`open` 时必须显式请求 `VSL_CAP_WRITE`。若依赖多文件原子可见或条件更新，同时要求 `VSL_CAP_ATOMIC | VSL_CAP_CONDITIONAL`。下面的 `base` 是此前解析得到的固定键，只有首提交传空切片。不要把空基线当作“随便覆盖 HEAD”。

```c
#include <vsl/vsl_transaction.h>

vsl_status save(const vsl_transaction_api* w, vsl_repository* repo,
                vsl_bytes base, vsl_bytes data, vsl_transaction** owner,
                vsl_commit_result* result) {
    const vsl_bytes branch = {NULL, 0};
    const vsl_string file = {"data/item.bin", 13};
    *owner = NULL;
    *result = (vsl_commit_result){0};
    vsl_status s = w->begin(repo, &branch, &base, owner);
    if (!s) s = w->put(*owner, &file, &data);
    if (!s) s = w->commit(*owner, result);
    return s;
}
```

调用者在处理结果后必须 `w->release(owner)`，包括错误路径。未提交时释放即放弃私有树。事务单线程使用，不同事务可并发。返回的 `revision`、`actual_tip` 只借用到事务释放。结果使用规则：

| 状态 | 处理 |
|---|---|
| `OK` + `COMMITTED_LOCAL` | 本地版本已提交，复制 `revision`。不代表远端已有该版本。 |
| `CONFLICT` + `NOT_COMMITTED` | 复制 `actual_tip`，核对并重建私有树；不要自动覆盖。 |
| 阶段操作失败 | 整批失效，不能再提交，释放事务。存储中允许留下未引用的预写内容。 |
| `OUTCOME_UNKNOWN` | 先核对历史，不自动重试。终态缺失或不一致时不能断言失败或成功。 |

只接受相对文件路径和 `/` 分隔符，拒绝空段、`.`、`..` 和反斜杠。`put` 新建父目录或修改已有文件，`remove` 只删文件，`move` 使用原生节点移动，目标已存在时拒绝。无编辑的提交不会调用 SDK。普通仓库打开仍拒绝 `VSL_CAP_PUBLISH`，需要远端确认时用独立发布模块显式绑定端点。

外部实现用 `register_writer` 一次注册读取表和写入表。描述符按值复制，共享 P3 注册寿命；用户回调不得抛异常。`begin` 成功交出私有句柄，`commit` 只调用一次，`drop` 最终销毁它。失败时应明确填入 `NOT_COMMITTED` 或 `COMMIT_UNKNOWN`。旧 `register_provider` 仍只接受只读描述符。

[纯 C 测试](../tests/c/test_repository.c)覆盖外部写入、只读限制、失败失效与注册寿命；[原生测试](../tests/cpp/test_lore_provider.cpp)覆盖内存及真实临时磁盘库、嵌套路径、零长度和大文件、放弃和失败批次、双写竞争、历史重开。SDK 专项探针另测 VSLB 和底层事件。
