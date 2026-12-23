# 归并后重新核对规则读取的输入算子类型

`BINDING_REGION` 允许规则读取未展开输入的根算子类型。原生 TopKey 生成路径用它判断聚合输入是否已经带有 TopKey 过滤。组归并可保留同一个输入 GroupId，同时改变其代表算子。旧历史仍命中该 GroupId，导致绑定回调没有重新读取当前类型。

回归通过有根搜索、组归并和重复表达式退役触发真实历史规范化。旧版本在 Filter 代表变为 Projection 后只有一次回调，本来应再读取一次。归并后类型仍为 Filter，以及在不可达处插入逻辑组的两组对照都保留旧完成记录。

参考本地 GPORCA 的 `CEngine::SExplorationHistory::Fill` 与 `Normalize`。它用组代表标识 opaque 节点，归并时只规范化组和表达式的身份。DuckDB 继续复用现有节点结构和输出坐标，在 `BINDING_REGION` 历史后缀追加已观察的根算子类型。规范化保留历史观测，新的绑定读取当前类型并参与查找。测试中 Projection 输入出现后产生一个额外的等价候选，原候选仍在 Memo 中。

规则、探索闭包、归并历史与原生 TopKey 共 86 项定向及相邻检查通过，0 跳过。Q16 完整搜索的九项对照一致。可选工作前后均为 366651。必需工作前后均为 279241。 原 300000 门在两种剪枝模式下仍耗尽。完整别名与探索闭包、原预算验收继续开放。[运行结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_opaque_region_root_type_v1/result.json)
