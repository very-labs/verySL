# 持久检查点的外置正文

`PersistentPublisher` 和 `PersistentReplica` 可以把长字符串写入独立不可变分段。重开时读取 SQLite 的检查点结构和引用，打开对应分段并校验元数据。`text_reader()` 读取指定区间，访问到的数据块才做内容校验。短字符串继续内联。需要传统全量校验时设置 `verify_blobs = true`。

## 构建和启用

开启 `VSL_BUILD_EXTENSIONS`、`VSL_BUILD_STORAGE` 和 `VSL_BUILD_BLOB_STORE`，链接 `verySL::vsl_storage`。关闭文件分段支持的构建仍可使用内联检查点。旧应用不配置 `blobs` 时保持原有行为。重开已外置的检查点时必须提供同一个分段库。

```cpp
#include <vsl/blob/store.hpp>
#include <vsl/storage/persistent.hpp>
#include <memory>

void save(vsl::compose::SharedSchema schema) {
    using namespace vsl::storage;
    Options options;
    options.blobs = std::make_shared<vsl::blob::Store>("segments");
    options.blob_threshold = 65536;
    PersistentPublisher publisher(open_sqlite("state.db"), schema, 21, 1, options);
    publisher.checkpoint();
    publisher.compact();
}
```

对已存在的内联数据库，首次设置 `blobs` 后仍按旧格式恢复，下一次本地检查点才生成外置引用。若要切回内联格式，先保留分段库配置，设置 `blob_threshold = SIZE_MAX` 并完成检查点。确认 `checkpoint_blobs()` 为空后可不带分段库重开。网络 `begin_checkpoint()` 继续发送自包含的数据，接收端安装时按自己的阈值本地化。外部发送方不能用普通网络检查点要求接收端解析本地引用。

## 提交、校验和清理

1. 冻结当前状态，流式把达到阈值的正文写入分段。已从同一有效检查点恢复且未修改的正文可以直接复用原引用。同一进程反复冻结时按不可变正文的弱引用复用分段，同行其他字段变动不影响复用。追加后的正文在再次冻结时分块重写。一个正文写完才产生引用，`step_checkpoint(max_chunks)` 仅限制本地检查点包数，单个大字段的文件写入可能耗时，建议由宿主安排执行线程。
2. 分段完成持久化后，检查点备用槽才保存引用。切换前复核分段可打开、元数据相符，并校验备用槽计数和摘要。开启严格校验还会逐个扫描正文。副本安装使用原有单次替换事务。异常中断、取消、竞争失败可能留下孤立分段，未切换的备用槽不会被当作恢复点。
3. 重开使用有效槽，检查身份、位置、逻辑大小预算、引用和状态摘要。缺失或错库会导致恢复失败。默认延迟模式仅在首次访问受损块时报告对应的正文错误，正常重开不代表已经验证全部内容。对需要在发出确认前检测介质损坏的应用，应开启严格模式。`compact()` 在删除日志前始终重新完整验证当前检查点引用的正文。
4. 清理时停止所有读写、安装、备份和检查点生成，取消或完成待写任务，重开所有共享此库的日志，汇总各自 `checkpoint_blobs()`，同时保留由其他模块、备份和宿主持有的引用。关闭所有日志对象、外置读者以及派生的快照和视图后才能离线回收。仅对确认无人使用的分段调用 `Store::erase`。枚举不能锁住之后的写者，禁止边发布边按枚举差集删除。数据库与分段目录要作为同一份快照备份。

## 资源边界

- `stats().checkpoint_bytes` 计入 SQLite 内的检查点包，外置分段大小可对 `checkpoint_blobs()` 返回的去重引用累加 `size`。`Options::limits` 仍按逻辑正文大小计费。
- 原始日志和幂等回执继续保存可重传的数据包，重开时保留的历史会被校验。要降低读量，应按重传策略执行 `compact()`，并在重试期限结束后按业务游标 `release_receipts_through()`。不会自动删除有重试价值的记录。
- 重开检查点使用 `Store::open_lazy`，逐一确认文件存在、长度和尾部引用，随后关闭句柄。即使禁用 mmap 也不为每个正文长期保留句柄。按需读取时重新打开文件并校验，成功取得映射的 `ByteView` 保留对应映射。映射仍需地址空间，常驻内存还受操作系统预读影响。`get()` 需要完整字符串，应优先使用 `text_reader()` 或 `read_text()`。

## 验证

[集成测试](../../tests/cpp/test_blob_persistent.cpp)使用独立 SQLite 发布端和副本，覆盖检查点冻结期间追加、切换失败回滚、错误分段库、故意破坏末块后的前缀读取和严格校验、全量网络安装、原引用复用及切回内联。启用 `VSL_BUILD_TESTS` 后执行以下命令。

```sh
cmake --build build/online --target test_blob_persistent
ctest --test-dir build/online -R '^vsl_blob_persistent$' -V
```

在 Unix 下可将文件描述符软限制设为 48，重开含 96 个分段的数据库。此用例禁用 mmap，分别验证普通和严格恢复、跨段访问、重复读取以及同行标题更新后的正文复用。

```sh
(ulimit -n 48 && build/online/test_blob_persistent --many-segments)
```
