# 外层 Pipeline 对自适应 CTE 模式的影响

同一个自适应 CTE 固定物理根，在批次索引有序、源顺序有序、批次索引有序三种结果收集配置下依次重放。每次均核对根指针、三个有序结果及消费者解析状态。

| 结果收集顺序 | 直接转发消费者 | 缓冲消费者 | 工作表行数 |
| --- | ---: | ---: | ---: |
| 批次索引 | 1 | 0 | 0 |
| 源顺序 | 0 | 1 | 0 |
| 批次索引 | 1 | 0 | 0 |

同一个 CostContext 给 CTE 根增加 12 字节读、12 字节写和 12 字节条件峰值。这些是模型估计。两种模式均未建立有数据的工作表，本次未测量交换峰值或复制字节。[可重放探针与结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_cte_outer_pipeline_v1/manifest.json)

`PhysicalCTE::BuildPipelines` 在当前 Pipeline 中构建查询侧。CTE 扫描把该 Pipeline 交给 `CanUseExternalInput` 检查，判定消费方 sink、链上算子和批次合同。后续调度仍可因资源、依赖环或背压回退。冻结生产者属性和消费者计数相同的情况下，外层 sink 已足以改变运行模式，并且同一固定根下次执行时会重新判定。

GPORCA 本地参考的 `CXformImplementCTEProducer` 在生成物理候选时描述可选策略，`CostCTEProducer` 消费同一候选上的物化标志和消费者数。DuckDB 在适用的候选中应保留已知的外层 Pipeline 能力，使用原生判定共同消费的能力描述。未知外层或可回退的候选保留自适应策略及相应资源义务。此证据确定了自适应模式分价需要补齐的输入，定价、背压留出及实际峰值继续开放。
