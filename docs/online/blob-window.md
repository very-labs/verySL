# 窗口正文的按需读取与流式接收

启用 `VSL_BUILD_WINDOW` 后链接 `verySL::vsl_window`，会自动引入 `verySL::vsl_blob`。外置正文仍使用 [窗口协议](window.md) 的 VSW2 引用页和 VWT1 数据块。窗口身份、记录 ID、修订、总长度与摘要由 `TextReference` 绑定。传输页不携带本地文件路径、物理偏移或存储 ID。

## 发布与追加

```cpp
vsl::window::Timeline timeline({42, 1, 2, 3, 4});
auto prefix = vsl::blob::Reader::memory("abc");
timeline.append_blob(1, 10, prefix, 1);
timeline.append_text(1, 3, "def", 2);
auto snapshot = timeline.text_reader(1);
auto range = snapshot.read(2, 3);  // cde
auto view = snapshot.try_view(0, 3);
```

`prefix` 也可以来自持久化存储。传入的 Reader 应提供不可变内容和可信的长度、FNV-1a 摘要。`append_blob` 和 `revise_blob` 直接使用其元数据，不扫描正文。非空正文始终外置，空正文按内联空串处理。宿主若使用不受信任的来源，可先调用 `verify()` 全量核对。FNV-1a 不能防止恶意篡改。

`append_text` 按总字节长度校验偏移，增量续算摘要，只在内存尾部添加数据。已发布的 Reader 和 View 可以跨追加、替换或删除继续读取。存在持有旧尾部的快照时，下次追加自动冻结旧尾部并开启新段。旧段按二进制进位合并为平衡树，冻结只复制对数级索引信息，所有历史正文仍共享。未持有快照时继续在原字符串上追加。分段不会自动落盘，长流可由宿主定期将快照写入新持久段，再通过 `revise_blob` 发布新版本。删除后索引保留该 ID，禁止在同一代内复用。

`text_reader` 对内联字符串创建独立内存副本，只有前缀时返回原 Reader，有尾部时返回持有组合内容的快照。组合内容没有独立的持久化 Blob ID。`try_view` 可以借用连续的前缀区间或单段尾部区间，跨界读取请用 `read_at`、`read` 或 `chunks`。

兼容接口 `read_text` 返回的 `string_view` 借用至该正文下次修改或容器销毁。连续区间优先借用原字符串、单个冻结段或请求范围的前缀 View。无法借用或跨段时只复制请求区间，相同偏移与实际长度复用缓存。为保证旧视图有效，各次请求的前缀 View 和区间副本会保留到正文修改，重叠范围可能重复占用内存。大量不同区间或内存受限时请用 `text_reader` 或 `read_chunk`。同一正文的缓存构建由互斥锁保护，支持多线程只读，底层 Source 也需支持并发读取。对 Timeline 的写入由宿主与其他访问互斥。跨更新持有数据请使用带所有权的 View。

## 接收到写入器

```cpp
vsl::blob::Reader receive(const vsl::window::Timeline& timeline,
                          const vsl::window::TextReference& ref,
                          vsl::blob::Writer& writer) {
    vsl::window::TextReader stream(ref, writer);
    while (!stream.complete()) {
        auto packet = timeline.read_chunk(ref, stream.offset(), 32768);
        if (stream.append(*packet) != vsl::window::Status::Applied)
            throw std::runtime_error("text transfer failed");
    }
    return writer.finish();
}
```

示例将本地生成的包直接交给接收端。实际传输时每块额外占用 `TextReader::overhead` 字节，`read_chunk` 只把所需范围读入返回包。获取过期修订可能抛出 `CursorError`，应重新获取页面并根据新引用重新开始。

接收器独占借用 Writer，宿主须让 Writer 在接收期间存活。新传输从空 Writer 开始。断点续传时，宿主先核实暂存数据对应同一个 `TextReference`，再传入已恢复的 Writer。非空 Writer 的 `size()` 不能超过 `ref.bytes`，且 `prefix_hash()` 必须返回已有前缀的 FNV-1a 摘要。接收器从 `writer.size()` 继续请求并续算摘要，无需重读前缀。若已有长度等于总长度，构造时还会核对全文摘要，通过后 `complete()` 立即为真。构造时条件不满足会抛出 `std::invalid_argument`。恢复前已写入的完整旧包重发会返回 `Stale`。

`append` 先核对包、身份、引用和偏移，再增量计算摘要，末块在总摘要通过后才写入。接收器仅保存进度和最近一个包的校验信息，内存预算还需计入传输包和 Writer 的缓冲。使用磁盘 Writer 可以避免在内存中保存整个结果。流式模式不提供 `text()`，宿主仅在 `complete()` 后调用 `finish()`。若校验失败或 Writer 抛错，已写入的前缀可能仍在暂存区，放弃传输时应丢弃该 Writer，不发布部分数据。

重复最近一次成功的包返回 `Duplicate`，更早且完全位于已写范围内的旧包可能返回 `Stale`，跨过当前进度的重叠包返回 `Conflict`，超前包返回 `Gap`。按 `offset()` 可以继续请求缺失的块。原有单参数 `TextReader` 仍累积完整字符串并逐字节核对重复范围。

## 回归验证

[窗口 Blob 测试](../../tests/cpp/test_blob_window.cpp) 使用虚拟 8 GiB 加 3 字节的零数据源，构建引用、分页及追加时读取量为零。跨界读取 6 字节仅触碰 2 字节前缀。另以 16 MiB 加 7 字节的正文验证 32 KiB 分块与计数 Writer，检查乱序、重发、摘要错误、写入限额、旧视图生命周期。虚拟数据源统计逻辑读取量，不代表实际文件缺页和物理内存占用。

8 个线程重复读取同一跨界区间，每个版本只读取一次前缀的 1 字节。另用计数源验证读取 512 字节和 17 字节的两个独立视图只请求 529 字节，重复读取首个区间仍复用旧视图。连续保留 4096 次追加的全部快照，核对首段地址共享、历史版本、整篇字节和最终摘要。
