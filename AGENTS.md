# AGENTS.md

Guidelines for humans and AI agents contributing to **verySL**.

## Build & Test Commands

```sh
# Configure and build (Release, CMake 3.21+, C11 + C++20)
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel

# Run full CTest suite
ctest --test-dir build -C Release --output-on-failure

# Focused test suites
ctest --test-dir build -C Release -R "^sdk_(deliver|validate|reload)$" -V
ctest --test-dir build -C Release -R "vsl_bind|vsl_m5_m6_sema|vsl_fuzz_10k" --output-on-failure
ctest --test-dir build -C Release -R ue --output-on-failure
python3 -m unittest discover -s prototype/tests -v

# Isolated read-only runtime SDK
cmake -S . -B build-runtime -DVSL_RUNTIME_ONLY=ON -DVSL_WITH_LORE=OFF -DCMAKE_BUILD_TYPE=MinSizeRel
cmake --build build-runtime --config MinSizeRel --parallel
```

UE Python bundle tests (`vsl_ue_bundle`, `vsl_ue_bundle_cli`) require `blake3` (`ue/VerySL/tools/requirements.txt`).

## Architecture & Boundaries

- **Parser & Grammar**: `grammar/verysl.ebnf` is the single normative grammar source; keep `src/codec/text/` and `prototype/vsl.py` aligned with it and with [docs/reference-spec.md](docs/reference-spec.md).
- **Zero domain keywords**: Do not add engine- or domain-specific keywords to core parser/model/wire layers; express domain semantics through Schema, Profile, Rules, or extensions (e.g., `ue/VerySL/`).
- **ABI & Public C Surface**: `src/c_api/` exposes the stable C11 ABI (`vsl_get_api`). Keep `VSL_WITH_LORE` optional (`OFF` by default) and isolated in `src/c_api/src/lore.cpp`.
- **Key modules**: `src/model/` (arena AST/diff/hash), `src/codec/text/` (lexer/parser/printer), `src/codec/wire/` (`.vslb`), `src/sema/` (scope/package/checks), `src/profile/`, `src/rules/` (R1–R4 lowering), `src/compose/`, `src/bind/` (memory sync), `src/host/`, `src/vcs/`, `src/runtime/` (read-only pack reader).
- **Optional online modules**: `prediction*`, `live_c`, `window*`, `storage*`, `blob*` are gated by CMake options (`VSL_BUILD_*`).
- **Diagnostics**: Check existing diagnostic codes in `docs/reference-spec.md` before adding or changing one; do not reuse a code for unrelated errors.

## Repository Rules

- 默认不写注释。优先用命名、类型、结构和测试表达意图，不复述代码或记录实现进度。
- 仅在必须解释代码难以表达的约束、原因或边界时写注释。修改实现时删掉失效和重复的注释，避免描述漂移。
- 每条注释最多两行，连续注释按一条计算。行注释、块注释和文档注释均适用。详细说明放入项目文档。
- 代码、测试和文档中不要写入个人信息、本机绝对路径或私有项目名称。示例使用通用占位符，测试使用虚构数据。保留协议和反射所需的正式标识。
- 设计文档和提交说明直接记录本仓库的需求、决策与验证结果。示例与基准应能在仓库内独立理解。
- 默认兼顾 Windows、macOS、Linux。优先标准库，平台 API 与条件编译收在所属模块的 HAL 实现内，公共头和业务逻辑保持平台无关。
- 显式包含所用标准头。文件操作用原生路径，协议路径统一分隔符后交给序列化器。递归解析注意 Windows 默认线程栈，用 RAII 恢复状态，避免逐层重抛。
- 所有测试必须放在 `tests/`（或 UE 插件/模块下的 `Tests/`）目录内，禁止与业务源码或工具脚本混放。
