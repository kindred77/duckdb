# 关系过滤改写读取冻结的比较基准

旧关系过滤规则先复制一份供 DuckDB 原生过滤规则改写的片段，再复制其中每个表达式，作为判断改写是否生效的基准。定向回归用绑定函数的数据复制计数区分这次额外复制，分别覆盖有候选和无候选的改写。

GPORCA 的 `CExpressionHandle` 可读取绑定表达式的局部算子和标量子项。DuckDB 在创建可变过滤片段时记录副本与 Memo 冻结算子的对应关系。当标量副本与冻结表达式精确相等时，改写前的比较基准直接引用冻结表达式。重映射后的表达式和片段合成的表达式仍保存独立基准。冻结引用受片段的 Memo 版本和修订检查保护。

最终 9 步增量构建和 82 项定向检查通过。观测函数数据的复制次数在无候选场景由 2 次减为 1 次，在生成扫描过滤候选的场景由 6 次减为 5 次，固定候选执行返回 9、10。列交换的对照覆盖两个绑定选项，相同绑定借用冻结表达式，重映射绑定保留独立基准，两者均未产生额外候选。实测指标为复制次数，标量相等性检查的净耗时仍待测量。

完整搜索的九项诊断对照一致，可选工作为 472394，必需工作为 305097。两种剪枝模式仍耗尽原 300000 预算。

完整 CBO 按准确测试名分九批执行 814 项，813 项通过、1 个原预算用例失败、0 项跳过。

原 DISTINCT 与 AVG 验收分别在第 431 行和第 38 行失败，失败后的语句未计入覆盖。全量验证后快进同步了 RocksDB 源码、测试及存储文档。六个 CBO 构建目标预演无需重建，10 项运行文件及 25 份 GPORCA 参考一致。第 1–6 项整体验收继续开放。[验收记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_frozen_filter_observation_v1/result.json) · [同步校验](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_frozen_filter_observation_v1/integration/result.json)
