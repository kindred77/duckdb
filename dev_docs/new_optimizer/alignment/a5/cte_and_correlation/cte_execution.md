# A5.4：固定 CTE 构造与执行切片

范围：接通原生固定配方的非递归物化 CTE 与 consumer。Task 6 / A5.4 仍进行中；CBO 的 CTE 统计、要求回推、producer 重优化和 Job 等待/恢复尚须接入，不能以这里的固定执行测试关闭整项。

## 当前源码中的实际入口

当前分支 `Planner` 的 FULL 路径先运行去相关化。`FlattenDependentJoins::DecorrelateIndependent` 在默认 `delim_join_as_cte=true` 时调用 `DelimJoinCTERewriter`，把相关域和原始输入改写成物化 CTE 与扫描。该设置已标记弃用，本切片不切换它来制造不同形态；配置为其他形态的完整产品范围仍保留在后续迁移中。

因此，默认相关查询需要先接通实际 CTE producer/consumer，而不是仅给不出现在默认计划中的 Delim 包装增加接口。最初两轮 Delim 测试在夹具检查阶段发现没有对应节点，记录为夹具错误，不计入功能 RED。随后真实 CTE 夹具确认了缺少固定构造服务。

## 原生构造合同

- `MATERIALIZED_CTE` 配方调用既有原生 `CreatePlan(LogicalMaterializedCTE)`；`COLUMN_DATA_SCAN` 对非递归 `LogicalCTERef` 调用原生扫描构造。producer、consumer 子树继续逐节点消费已选配方，不重新选择 Join 算法。
- 复用原生工作表、交换、consumer 注册、顺序与重复执行机制。物化/流式/混合的管线选择仍由既有原生服务处理；本切片没有把内部执行模式宣称为已经完成 CBO 定价的固定选择。
- 构造前解析类型并校验 lexical scope：非递归 producer 在自己的定义中不可见，consumer 可访问可见祖先；producer 身份唯一，consumer 列数及包含排序规则的类型必须与 producer 一致。非法请求在数据源依赖回调之前拒绝。
- 去相关化会为非 MARK 连接保留 `mark_types`；原生 Hash/NL 内核不消费这部分元数据，因此放行非 MARK 连接中未被内核使用的标记元数据。实际 Delim 状态及尚未接通的 MARK 元数据语义继续拒绝，不能据此宣称全部相关连接已支持。

GPORCA 的 `CPhysicalCTEProducer` 负责向孩子传递要求，consumer 的属性依赖 producer 的派生上下文；本切片只接通 DuckDB 的执行与所有权基础，后续请求和统计流程仍按同一 Memo/Job 合同实现。两份参考是本轮实际读取快照，不冒充原 A0 冻结版本。

## 验证范围

最终定向 **3 项**、相邻 **55 项通过，0 跳过**（计数重叠，12 秒）。验证期间相关 123 份源码、7 份运行文件、13 份参考指纹一致，原有 43 份工作文件保留；见[验证证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_execution_v1/result.json)。首个实际 CTE 服务 RED 为 3 项测试、9 处失败事件（含 2 处未捕获的缺少服务异常），与前述夹具错误分开记录。

- 默认去相关化后的 LATERAL 查询，包含重复外层键、NULL、空列表与列表内 NULL；HASH/NL 两种固定算法分别核对完整 8 个元组，绑定器销毁后同一物理根执行三次。
- CTE 工作表与扫描引用保持同一 owner，全部 Join 均保持指定内核，未选算法不会被旧规划器重新选入。
- 双 consumer 的序列 producer 每次执行仅求值四次，两侧读取同一结果；同一物理根重复三次，序列值分别为 1–4、5–8、9–12。这个可观察行为验证 volatile 求值次数，不把仅用于 DML 的内部 `cte_body_has_side_effects` 标志当作序列的判据。
- 外来 producer、错误类型、错误列数、无递归定义的 recurring 引用，以及 producer 自引用均在依赖回调前拒绝。

完整结果、共享所有权和重复执行证据仅覆盖上述固定图。CTE 统计对、多个 consumer 的不同要求回推、producer 重优化、搜索依赖等待/恢复、资源定价/拒绝、取消/关闭、其他相关节点和配置分支，以及 A6 完整产品与性能验收仍待完成。CBO 主入口未因此放行尚未接入 Memo/搜索的 CTE 图。
