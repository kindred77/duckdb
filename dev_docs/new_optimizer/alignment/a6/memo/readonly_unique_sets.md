# 从冻结布局派生结构唯一性

冷读取投影的结构唯一性时，旧路径复制冻结算子，为孩子构造空布局节点，再调用原生唯一性推导。反例能找到透传的主键，同时记录到一次与该主键证明无关的标量绑定复制。

GPORCA 的 `CExpressionHandle::DeriveKeyCollection` 从附着表达式或孩子的已派生性质读取键，扫描和投影分别派生和传递自身的证明。DuckDB 从冻结算子、输出绑定、孩子绑定及孩子的结构证据推导本地唯一集合。普通优化器和 CBO 继续共用主键约束、聚合分组及投影映射算法。扫描表目录回调继续使用独立的绑定数据。透传节点只保留其输出中仍完整可见的键。

原有候选构造和固定计划提取继续负责真正的逻辑及物理计划对象。其他原生性质接口与第 1–6 项整体验收继续开放。

21 步单并发构建、32 项 CBO 定向检查及 116 项关系统计和 `LIMITED_DISTINCT` 对照通过。冷读取的非键表达式复制从 1 次降至 0 次。保留主键列时继续取得其唯一集合，过滤投影裁掉该列时返回空集合。完整 CBO 分九批执行 804 项，803 通过、0 跳过，唯一失败为原预算门。

完整搜索的九项诊断对照一致，成本 DAG 差异为零，可选工作 476455、必需工作 305203 均保持。两种剪枝模式仍耗尽原 300000 预算。原 DISTINCT 第 431 行和 AVG 第 38 行仍失败，失败后的语句未纳入覆盖。验证前后 20547 项源码、10 项运行输入、18 份参考及原有 290 项内容保持。[验收记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_readonly_unique_sets_v1/result.json)

发布前快进同步远程存储调优材料及一份 RocksDB 测试源码。本批源码和运行文件保持，六目标构建预演无需重建。[快进核对](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_readonly_unique_sets_v1/integration.json)
