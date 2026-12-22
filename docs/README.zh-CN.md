# verySL 文档索引

[English](README.md) · [简体中文](README.zh-CN.md)

按主题查找设计、规范与接入文档。

## 入门与接口
- [positioning.md](positioning.md) — 语言定位与核心设计原则
- [use-cases.md](use-cases.md) — 典型使用场景与可运行示例
- [api-guide.md](api-guide.md) — C 与 C++ 接口地图
- [c-abi.md](c-abi.md) — 稳定 C11 函数表 ABI 架构

## 语言与二进制规范
- [reference-spec.md](reference-spec.md) — 正式规范性语言说明书（英文；文法见 [../grammar/verysl.ebnf](../grammar/verysl.ebnf)）
- [spec.md](spec.md) — 统一寻址与分组元信息详细说明
- [metadata.md](metadata.md) — 元信息分组、引用与独立声明
- [wire-format.md](wire-format.md) — `.vslb` 二进制线格式
- [memory-layout.md](memory-layout.md) — 内存布局与视图约定

## 架构、包与版本
- [architecture.md](architecture.md) — 分层架构总览
- [decisions.md](decisions.md) — 关键设计决策记录
- [language-package-vfs.md](language-package-vfs.md) — 包、寻址与 VFS 适配
- [project-cache.md](project-cache.md) — 项目级内容寻址缓存
- [shipping-bake-architecture.md](shipping-bake-architecture.md) — `bake` 与独立只读运行时 SDK
- [versioning.md](versioning.md) — Schema 与资产版本说明
- [version-store.md](version-store.md) — VersionStore 与 Provider 注册表设计
- [lore-provider.md](lore-provider.md) — 可选 Lore 后端能力核对
- [lore-local.md](lore-local.md) — 可选本地 Lore 与纯 C 事务

## 运行时内存同步
- [runtime-bind.md](runtime-bind.md) — 引擎无关的单向原语、`vsl_bind` 与批处理扩展

## 在线复制、窗口与持久化
- [online.md](online.md) — 在线复制与恢复指南
- [online-bench.md](online-bench.md) — 在线复制基准记录
- [layer-sync.md](layer-sync.md) — 稀疏编辑与队列同步
- [live-c.md](live-c.md) — Live C 接口与生命周期
- [feedback.md](feedback.md) — 预测与操作回执
- [persistence.md](persistence.md) — 持久恢复与存储回调
- [journal-faults.md](journal-faults.md) — 日志故障与恢复验证
- [store-concurrency.md](store-concurrency.md) — 存储并发约束
- [storage-c.md](storage-c.md) — 存储 C 接口
- [window.md](window.md) — 分页窗口与实时后缀
- [window-c.md](window-c.md) — 窗口 C 接口
- [window-cache.md](window-cache.md) — 离线页与文本缓存

## Blob 模块
- [blob.md](blob.md) — Blob 概览
- [blob-blocks.md](blob-blocks.md) — 分块模型
- [blob-c.md](blob-c.md) — Blob C 接口
- [blob-cache.md](blob-cache.md) — Blob 缓存
- [blob-live.md](blob-live.md) — Blob 实时同步
- [blob-persistence.md](blob-persistence.md) — Blob 持久化
- [blob-store.md](blob-store.md) — Blob 存储
- [blob-window.md](blob-window.md) — Blob 窗口

## 领域扩展（Unreal Engine）
- [../ue/VerySL/README.md](../ue/VerySL/README.md) — UE 插件集成与离线蓝图/依赖查询
- [../ue/VerySL/ue_asset/README.md](../ue/VerySL/ue_asset/README.md) — `ue_asset` 离线读取、Codec 与测试
- [../ue/VerySL/ue_asset/docs/bootstrap.md](../ue/VerySL/ue_asset/docs/bootstrap.md) — Bootstrap 反射与元数据导出
- [../ue/VerySL/ue_asset/docs/graph-node-registry.md](../ue/VerySL/ue_asset/docs/graph-node-registry.md) — 图节点注册表
- [../ue/VerySL/ue_asset/docs/ue-asset-bridge.md](../ue/VerySL/ue_asset/docs/ue-asset-bridge.md) — Codec 分层扩展与迁移
- [../ue/VerySL/ue_asset/docs/ue-asset-representation-architecture.md](../ue/VerySL/ue_asset/docs/ue-asset-representation-architecture.md) — UE 资产统一表达架构（`EventGraph`、`#[UeMeta]`、`#[UeSlot]`、`#[UeResidual]`）
