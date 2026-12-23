# Group 探索收尾复用已完成成员

定向回归在初始表达式完成后、所属 Group 收尾前插入无关逻辑计划。源组的逻辑性质版本保持，旧调度仍为同一个孩子创建了两次 Group 探索任务。全局规则对照会重新执行规则，因此保留重新验证。

GPORCA 的 `CJobGroupExploration::FScheduleGroupExpressions` 从已调度成员之后继续，检查成员是否已探索并排除循环依赖。DuckDB 的 Group 现在按自身的逻辑性质版本保留非循环成员列表，并使用成员自己的完成证明判断是否需要补做。证明核对 Memo 修订、逻辑性质、额外依赖和局部预算。初始任务退出但尚未发布证明的成员继续进入收尾，解析别名和回滚的组入口仍由现有任务身份校验负责。

29 步单并发构建和 68 项定向检查通过。局部规则的孩子任务由 2 次降至 1 次。全局规则和孩子新增等价表达式的对照均保留重验。完整搜索九项诊断对照一致，成本 DAG 差异为零，可选工作保持 473070、必需工作保持 305203。两种剪枝模式仍耗尽原 300000 预算。

快进同步前冻结的 809 项 CBO 用例分九批运行，808 通过、1 个原预算失败、0 跳过。DISTINCT 第 431 行和 AVG 第 38 行仍失败，失败之后的语句未计入覆盖。同步前的完整验证覆盖 20547 项源码、10 项运行输入及 25 份 GPORCA 参考，保留原有 290 项工作内容。

首次快进合入涉及存储与公共文件系统，Linux 上串行重编 54 步，复跑 68 项探索检查和 Q16 三种模式，结果与同步前一致。随后快进合入的提交只涉及 RocksDB 和存储文档，六个 CBO 构建目标的预演无需重建，10 项运行输入保持一致。第 1–6 项整体验收继续开放。[验收记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_inflight_group_closure_v1/result.json) · [同步验证](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_inflight_group_closure_v1/integration.json)
