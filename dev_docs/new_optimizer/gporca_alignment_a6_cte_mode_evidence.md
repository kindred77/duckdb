# 固定 CTE 计划的模式、搬运与内存估计

第 3 项的缺口已在当前固定计划上复现。使用现有三种 CTE 计划形态，分别选定 CostContext，导出固定物理根，并对同一根执行三次。每次结果与独立 SQL 对照一致。三种形态的 producer 都估计为 3 行、每行 8 字节。表中读写值为 CTE 根成本扣除两个固定孩子之后的增量。

| 执行形态 | 直接 / 缓冲 / 物化消费者 | 实际工作表行数 | CTE 估计读取 / 写入（字节） | 条件峰值估计（字节） |
| --- | --- | ---: | ---: | ---: |
| 直接转发 | 1 / 0 / 0 | 0 | 24 / 24 | 24 |
| 物化 | 0 / 0 / 2 | 3 | 24 / 24 | 24 |
| 混合 | 1 / 0 / 1 | 3 | 24 / 24 | 24 |

这说明直接转发支付了完整内容的物化搬运估计。工作表行数只证明是否保存了 producer 行，不能推算交换、消费者或整个查询的总峰值。九次重放均核对了固定根、结果、已解析消费者和工作表行数。本次未覆盖实际缓冲路径。探针对应 `3fa950fd7ff`，链接库哈希与前一验证纪元一致。随后快进合入的变更均为 Rocks 文件及存储文档，六个 CBO 相关目标的构建预检均无需重建。[探针和日志](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_cte_mode_evidence_v1/manifest.json)

`NativeCTEParameters` 冻结线程、顺序、类型和 producer 能力，`CostOperation::CTE` 始终给 producer wrapper 加一次全量读写、阻塞启动成本和条件物化估计。消费者仍各自通过 scan 计费。实际模式在构建 Pipeline 时由 `CanUseExternalInput`、`CanStopSourceEarly`、源分区及批次条件决定，也受后续依赖修正和资源准入影响。现有 `CBO fixed CTE fanout reselects native modes when the memory budget changes` 已覆盖相同固定根在不同内存配置间切换。故只看 consumer 数、SQL 的 `AS MATERIALIZED` 或 producer 顺序均不足以证明模式。

本地 GPORCA 的 `CXformImplementCTEProducer` 在候选入口检查物化是否适用，`CostCTEProducer` 消费明确的 `FMaterialize`、消费者数和 rebind 次数。已物化模式承担一次执行与搬运，重复执行分支为额外消费者计 producer 重跑。DuckDB 对齐这种职责归属，保留自身 Pipeline 的动态准入与交换回退。

实施顺序如下。

1. 在固定 producer 与 query 配对时形成同一份模式合同，表达可用执行模式及资源条件，包含批次、顺序、提前停止、重扫、依赖、递归与副作用。优先复用原生 Pipeline 的能力声明与准入判定。需要外层 Pipeline 或运行期决策时保留自适应合同，并把可选回退的代价和资源义务一起传递。
2. 让 producer、消费者、成本下界、准入和最终物理构造共同消费该合同。分开计 producer 执行次数、一次物化写入、实际消费者读取、缓冲和必要/条件峰值。改动扫描读取前先核对已有消费者 scan 项，避免重复计费。只有原生构造及准入能保证排除的模式才可从对应资源义务中去掉。
3. 先用上表固定图验证不同模式的搬运估计与实际发布一致，再覆盖缓冲、运行期内存切换、取消/重扫、依赖回退和硬内存条件。之后复查既有留出与实际峰值，以及原 DISTINCT 第 431 行和 AVG 第 38 行。

本轮提交可重放的缺口证据。生产模式、成本、资源合同及第 1–6 项均继续开放。
