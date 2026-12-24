# `DataRef` 核心语法与 `PayloadIndex` 多级重定向设计

## 1. 目标与边界

- **核心层（`grammar/verysl.ebnf`、`src/model/`、`src/codec/`）**：零领域关键字，不感知 UE、`BulkData`、`FPackageTrailer`、`Oodle` 或任何文件字节偏移。
- **扩展层（`ue/VerySL/ue_asset`）**：负责把 `@` 逻辑引用解析为 `.uasset`/`.umap` 内部 `(offset, compressed_size, raw_size)`，并提供 `SavedHash` 驱动的 O(1) 缓存与校验。
- **归属原则**：Payload 引用只放在**资产自身的 `.vsl`** 中；外部 `.vsl` 一律通过资产逻辑路径间接引用（如 `/Game/UI/ZenIcon.Texture.SourceData`），不复制 `id`、`digest`、`size` 或 `sidecar`。

---

## 2. 核心语法：`data-ref`（结构化，无引号）

在 [grammar/verysl.ebnf](../../../../grammar/verysl.ebnf) 中将 `data-ref` 从不透明字符串升级为结构化节点，并复用现有 `(...)` 参数块：

```ebnf
data-ref     = "@" , data-locator , [ "(" , [ member , { sep , member } , [ sep ] ] , ")" ] , [ "#" , data-digest ] ;
data-locator = "#" , decimal-id
             | path-body
             | STRING ;
data-digest  = IDENT , ":" , digest-hex
             | digest-hex ;
```

示例：

```vsl
// 1. 最简索引（默认取源包 FPackageTrailer #0）
A = @#0

// 2. 逻辑 ID / 路径 + 完整性摘要（零引号）
B = @a9858ab41c59a319#blake3:4878ca0425c739fa
C = @textures/icon.png#sha256:9f86d081884c7d65

// 3. 结构化参数（复用 VSL 原生 member / sep / literal / ref）
D = @#0(codec = oodle, raw = 262144, comp = 9372)#iohash:a9858ab41c59a319
E = @textures/icon.png(mime = "image/png", w = 512, h = 512)#blake3:4878ca0425c739fa
```

- **引号形式 `@"..."`**：仅作为 `data-locator` 的普通 `STRING` 兜底（当路径含空格或特殊字符时使用，如 `@"dir with space/icon.png"`），**不做**旧版字符串微语言解析（`755a2f2` 尚未发布至 `labs/main`，无历史包袱）。
- **无引号优先**：常规场景全部走 `@#0`、`@<id>#<algo>:<hex>`、`@<path>(k = v)#<algo>:<hex>`。
- **自定义扩展支持**：
  - 语法层：`params` 直接复用 VSL 原生 `k = v` 参数块，任意业务/引擎扩展字段无需改文法；
  - 消化/解析/解压层：通过 **可注册接口** 扩展自定义 `locator scheme`、自定义校验算法与自定义解压器，核心库零硬依赖。

---

## 3. 模型层：`DataRefRec`

在 `vsl::Model`（`src/model/include/vsl/model/arena.hpp`）中新增表 `data_refs`（索引 `0` 为哨兵），不增加 `ValueRec` 体积：

```cpp
struct DataRefRec {
    u32 locator = 0;      // interned string: "#0" | "a9858ab4..." | "textures/icon.png"
    u32 params = 0;       // ContainerId (ContainerKind::Paren), or 0
    u32 digest_algo = 0;  // interned string: "blake3" | "iohash" | "sha256" | "sha1", or 0
    u32 digest_hex = 0;   // interned string (lowercase hex), or 0
    u32 span = kNullId;
};
```

- `ValueKind::DataRef` 的 `payload` 指向 `m.data_refs` 索引。
- 同步更新：`validate.cpp`、`hash.cpp`、`diff.cpp`、`arena.cpp`、`printer.cpp`、`model_json.cpp`、`vslb.cpp`（`.vslb` 新增可选 `data_refs` 段或保持版本兼容）、`prototype/vsl.py`。
- 摘要省略算法名时的默认推断（位于扩展层，不在核心写死）：
  - 40 位 hex → `iohash`（UE `FIoHash` / BLAKE3-160）
  - 64 位 hex → `blake3`

---

## 4. `ue_asset` 多级重定向与 `PayloadIndex`

### 4.1 寻址链（无 offset 持久化）

```text
外部 .vsl
  └─▶ /Game/UI/ZenIcon.Texture.SourceData          (逻辑路径，无 hash/offset)
        └─▶ 资产自身 .vsl: @a9858ab41c59a319       (DataRefRec: locator + params + digest)
              └─▶ PayloadIndex 缓存（key = SavedHash）
                    ├─ 命中：O(1) 返回 (file_offset, compressed_size, raw_size, access_mode)
                    └─ 未命中：只读包尾/包头重建索引
                          ├─ FPackageTrailer：seek(size - 20) → 读 28 + N*49B 查找表
                          └─ ExportMap：仅读 [0, TotalHeaderSize) 建 name → (offset, size)
```

### 4.2 接口草案（`ue/VerySL/ue_asset/include/vsl/ext/ue_asset/payload_index.hpp`）

```cpp
struct ResolvedPayload {
    std::string id_hex;
    u64 file_offset = 0;
    u64 compressed_size = 0;
    u64 raw_size = 0;
    u8 access_mode = 0;      // 0 = local, 1 = referenced, 2 = virtualized
    u8 compression = 0;      // 0 = none, 3 = oodle, 4 = lz4
    bool header_parsed = false;
};

struct AssetPayloadIndex {
    std::string asset_path;
    std::string saved_hash_hex;
    PackageTrailerLayout trailer;
    std::unordered_map<std::string, size_t> id_to_entry;
    std::unordered_map<std::string, size_t> id_prefix_cache;
};

bool build_payload_index_from_file(const std::string& path,
                                   AssetPayloadIndex& out,
                                   std::string& err_out);

bool resolve_payload(const AssetPayloadIndex& index,
                     std::string_view locator,
                     ResolvedPayload& out,
                     std::string& err_out);

bool read_payload_bytes(const std::string& path,
                        const ResolvedPayload& resolved,
                        bool raw_compressed,
                        std::vector<u8>& out,
                        std::string& err_out);

bool verify_payload_digest(std::span<const u8> bytes,
                           std::string_view algo,
                           std::string_view expected_hex,
                           std::string& err_out);
```

偏移计算公式（O(1)）：
- `access_mode == 0 (local)` → `file_offset = trailer.payload_segment_offset + entry.offset_in_file`
- `access_mode == 1 (referenced)` → `file_offset = entry.offset_in_file`
- `access_mode == 2 (virtualized)` → 返回明确的 `virtualized payload requires DDC/IoStore` 错误

### 4.3 `SavedHash` 缓存失效策略

- 读取 `.uasset` 头部固定 20 字节 `SavedHash`（UE 5.6+ 位于偏移 `24..44`），未变化则直接命中内存/本地缓存；
- `vsl-ue` 每次修改都会重算 `SavedHash`，UE Editor 重存也会更新 `SavedHash`，因此缓存无需手动清理；
- 对于不含 `SavedHash` 的旧版本包（UE4 / UE5.0–5.5），回退为 `(file_size, mtime)` 失效键。

---

## 5. 可扩展注册机制与可选解压 / CLI

- **零强依赖**：核心与默认 `ue_asset` 不链接 Oodle / LZ4 / Zstd SDK。
- **三类可注册扩展点**（`DataRefExtensionRegistry`，默认放 `ue_asset`，按需可上移至 `vsl_host`）：
  1. **`DataRefResolver`**（按 `scheme` / `locator` 匹配）：内置 `#N` / `<hex>`（`FPackageTrailer`）、相对路径（sidecar 文件）；允许外部注册 `iostore:`、`ddc:`、`pak:`、HTTP 或项目私有存储协议。
  2. **`DigestVerifier`**（按 `digest_algo` 匹配）：内置 `blake3`、`iohash`（BLAKE3-160）、`sha1`；允许外部注册 `sha256`、`xxhash64` 等校验算法。
  3. **`PayloadDecompressor`**（按 `codec` 匹配）：内置 `none`（纯标准库直读）；可选通过 `dlopen` / `LoadLibraryA` + `VSL_OODLE_LIB` / `--oodle <path>` 挂接 `oodle`，或注册 `lz4` / `zstd` 等自定义解码器。
- **CLI（`vsl-ue payload`）**：
  - `vsl-ue payload <asset.uasset|.umap> [--json]`：只读头/尾，列出全部 Payload ID、大小、`access_mode`、`compression`；
  - `vsl-ue payload <asset> --get <idx|id-prefix> [-o <out.bin>] [--raw] [--oodle <lib>]`：按索引或 ID 前缀提取并校验；
  - `vsl-ue payload <asset> --emit-ref`：输出可直接粘贴进资产 `.vsl` 的 `@<id>(codec = ..., raw = ..., comp = ...)#iohash:<id>`。

---

## 6. 分期实施计划

1. **Phase 1 — 核心 `DataRefRec`**：更新 `grammar/verysl.ebnf`、`src/model/`、`src/codec/{text,json,wire}/`、`prototype/vsl.py` 及 `test_c1w.cpp` / `test_vsl.py`。
2. **Phase 2 — `PayloadIndex` + `FCompressedBuffer` 读取**：新增 `payload_index.hpp/.cpp`（只读 tail/header、O(1) 解析、`SavedHash` 缓存、BLAKE3/IOHash 校验、`Method=0` 原样读 + 可选 Oodle 动态加载）。
3. **Phase 3 — `vsl-ue payload` CLI 与实测**：在 `ZenIcon.uasset` 上端到端验证列出、`--emit-ref`、提取与校验。
4. **Phase 4（按需）— Sidecar 提取**：纹理 PNG / 缩略图 JPEG 回退与网格 LOD0 JSON 导出。

---

## 7. 待确认项

1. `.vslb` 线格式是否随 `DataRefRec` 升一次次版本号（或复用现有字符串兼容）？
2. `data-locator` 的裸写法允许 `path-body`（不含空格）+ `#` + 索引（`@#0`），是否还需要直接允许 `@#` 后面跟 `0x...` 或任意十六进制串（如 `@0a1b2c` 以数字开头）？建议在 lexer 中允许 `data-locator` 以数字开头的纯 hex 串。
