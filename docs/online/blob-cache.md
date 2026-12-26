# 窗口缓存的 Blob 读写

启用 `VSL_BUILD_STORAGE` 和 `VSL_BUILD_WINDOW`，链接 `verySL::vsl_window_cache`。沿用[窗口缓存](window-cache.md)的身份、权限域、版本和淘汰预算。仅依赖 SQLite 与 `vsl_blob` 的通用读取接口，无需独立文件分段后端。

```cpp
#include <vsl/window/cache.hpp>
#include <algorithm>
#include <cstdint>
#include <string>

std::string preview(vsl::window::Cache& cache, const vsl::blob::Reader& input) {
    if (!cache.store_blob(42, 7, input)) return {};
    auto reader = cache.open_blob(42, 7);
    if (!reader) return {};
    return reader->read(0, std::min<std::uint64_t>(512, reader->size()));
}
```

`store_blob(id, revision, reader)` 从偏移 0 顺序读入，每次最多 64 KiB。缓存用传入的 ID、修订和源的长度、摘要生成目标引用。输入与目标可以属于不同的命名空间。超过预算或版本过旧时不会读取输入。写入分块的同时计算全文摘要，摘要不符时返回 `false` 并回滚。源读取异常会回滚后向调用方传播。单次导入持有写事务，其他写者需要等待。对慢速网络输入，建议先在事务外接收完毕，再从本地数据源导入。单个缓存句柄由宿主串行使用。

`store_text` 和 `store_blob` 使用同一套块表。新增的摘要表与正文在同一事务中提交，`read_text` 可以继续读取。旧库中未记录全文摘要的文本仍可用 `read_text`，`open_blob` 对这些条目返回 `std::nullopt`。重新缓存后即可获得 Reader，升级和重开均不扫描旧正文。

## 只读快照与按需校验

首次调用 `open_blob(id, revision)` 时，文件数据库会切换到 SQLite WAL 模式，切换时可能需等待已有事务结束。内存库和无法启用 WAL 的存储环境不支持该接口，打开失败抛出异常。每次成功打开都会建立独立的只读连接与读事务。缺少条目、修订不符、超出当前字节预算或摘要元数据损坏时返回 `std::nullopt`。只读快照不更新 LRU，缓存仍可按原策略淘汰这条记录。

打开时核对元数据，不扫描正文。`read_at` 直接填充调用方缓冲区，按需读取并校验每个相交的 64 KiB 块。缺失或损坏的块导致读取抛出异常，此时应丢弃本次输出缓冲区并重新获取数据。只读连接不会删除缓存条目。调用 `verify()` 才会遍历全文核对摘要。校验用于检测损坏，权限与真实性由宿主保证。

SQLite 列指针的有效期受查询语句限制，因此非空区间的 `try_view` 返回空。可使用 `chunks` 按块处理，或使用 `read` 取指定区间。`materialize` 会分配完整正文，只有确实需要连续副本时才调用。字节区间的 UTF-8 字符边界由调用方处理。

Reader 及其副本共享同一快照，同一快照内的读取会串行执行。替换、淘汰、`clear()` 或销毁原缓存后，已经取得的 Reader 仍能读取原版本。切换权限前应主动停止使用并释放旧 Reader。所有副本释放后，快照随连接关闭。长时间持有快照会延迟 WAL 回收，WAL 和每个连接的 SQLite 页缓存不计入 `CacheBudget`。应用应控制同时打开的快照数量，使用结束及时释放。

## 回归

[读写测试](../../tests/cpp/test_blob_cache.cpp)检查预算拒绝、64 KiB 输入上限、跨块访问、摘要失败回滚、只读快照跨替换与清空、另一连接未提交写入时的可见性、旧库兼容及局部损坏。

```sh
cmake -S . -B build/p8-cache -DVSL_BUILD_STORAGE=ON -DVSL_BUILD_WINDOW=ON -DVSL_BUILD_TESTS=ON -DVSL_BUILD_BLOB_STORE=OFF
cmake --build build/p8-cache --target test_window_cache test_blob_cache --config Release
ctest --test-dir build/p8-cache -C Release -R '^vsl_(window|blob)_cache$' --output-on-failure
```
