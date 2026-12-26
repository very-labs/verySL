# 窗口离线缓存

同时启用 `VSL_BUILD_WINDOW=ON` 和 `VSL_BUILD_STORAGE=ON` 后，链接 `verySL::vsl_window_cache`。缓存使用 SQLite，页面沿用 `vsl_window` 的快照格式。只启用窗口时可以直接使用内存 `Window`，无需 SQLite。

## 离线重开与续传

```cpp
#include <vsl/window/cache.hpp>
using namespace vsl::window;

void save(const std::filesystem::path& file, const Timeline& server, Identity id) {
    Cache c(file, {"host", "reader", "posts", 7}, id, {8u << 20, 64, 1});
    auto page = server.latest(50);
    if (c.store(0, page) && !page.records.empty())
        c.store(-1, server.before(page.before(), 50), false);
}
```

1. 重启时用相同参数打开 `Cache`，`latest()` 返回上次聚焦的页面。离线先调用 `Window::reset(*page)`，按需 `load(-1)` 并 `merge`。应用分配有符号槽号，连续槽表示相邻页面。`load(slot, true)` 将命中页设为新视口。`latest()` 不会主动访问服务端。
2. 重连后把 `page->position()` 交给 `Timeline::resume`，逐包 `decode` 并 `merge`。仅在成功应用后推进订阅，`has_more` 为真时继续。历史过期、身份变化或出现缺口时，重新请求当前范围快照并 `reset`。重新授权前不要展示旧缓存。
3. 把合并后的完整视口快照写回。`store` 拒绝增量包、错误身份和较旧水位。聚焦页前进时，事务内淘汰旧水位页面，同一水位必须匹配来源游标和尾部位置。后台预取传 `focus=false`，已有视口时不能推进水位。首次存入的页面自动聚焦。

## 隔离、预算与错误

作用域由宿主、用户、订阅、权限版本和完整 `Identity`（集合、世代、排序、可见范围、基线）组成。前三项是非空、最多 4096 字节的不透明标识。由宿主先验证当前权限，并提供稳定标识。权限切换前可调用旧句柄的 `clear()` 清理旧域。不同域不会互相回收。数据库是明文，校验只检测数据损坏，宿主负责文件权限和存储保护。

每个作用域的 `CacheBudget` 依次限制编码后有效载荷字节数、条目数、视口两侧优先保留的槽数。每页或每份文本各占一条。先按最近最少使用顺序回收远页与文本，再回收邻页，最后保留视口。缩小预算后重开会立即裁剪。`usage()` 不包含 SQLite 元数据、日志或已释放的数据库空间。内存视口另由传入 `Window` 的 `Limits` 参数控制。

`store` 和 `store_text` 因预算、失效或输入源提前结束而返回 `false` 时，原数据和淘汰结果一起回滚。超出窗口协议上限或结构无效的页面沿用 `encode` 的异常。读取未命中、版本不同、范围越界或校验失败返回 `std::nullopt`，检测到损坏时丢弃该条目。SQLite 打开、锁超时或 I/O 失败抛出异常，调用方可绕过缓存继续在线操作。单个句柄的操作由调用方串行化，多个连接用 SQLite 事务协调，读取会更新访问顺序。

## 大文本

`store_text(id, revision, bytes)` 保存独立的版本化文本。同一 ID 的新修订原子替换旧修订。对超大输入，使用 `store_text(id, revision, size, source)`，回调接收字节偏移与最多 64 KiB 的可写缓冲区，填满后返回 `true`。回调运行于写事务内，不可重入该缓存。窗口页可仅携带摘要，宿主用记录 ID 和修订关联完整文本。

`read_text(id, revision, offset, count)` 返回精确字节区间，只读取并校验相交块。空文本或末尾零长度请求返回空字符串。调用方按需选择 UTF-8 字符边界。额外内存随请求长度和单块大小增长，页面读取按单个编码包解码，不扫描其他页的正文。

## 验证

```sh
cmake -S . -B build/cache -DVSL_BUILD_STORAGE=ON -DVSL_BUILD_WINDOW=ON -DVSL_BUILD_TESTS=ON
cmake --build build/cache --target test_window_cache --config Release
ctest --test-dir build/cache -C Release -R '^vsl_window_cache$' --output-on-failure
```
