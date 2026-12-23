# Task 8：原生公共聚合候选与状态共享

状态：选定稳定绑定切片已验证；完整聚合族、Task 8 与 A5/A6 继续开放。
基线 `22ab958ad67`；[结果与范围](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_common_aggregate_v1/result.json)、[源码/运行身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_common_aggregate_v1/identity.json)。

## 原生职责与 Memo 边界

原生 AVG 改写的阳性对照产生 SUM(v)、原 COUNT(v) 和 helper COUNT(v)。随后同一原生 CommonAggregateOptimizer 把两个 COUNT 合为一个，保留结果类型、列绑定及 17.5/4 的完整结果；当时 CBO 缺少这个候选，存在性检查实际失败。

新增第五条聚合规则 `native_common_aggregate`，使用 COMMON_AGGREGATE 选项和现有冻结策略。匹配区域必须以 Projection 开始，经过投影链到 Aggregate，输入保持不透明 Group；共享原生消除与父投影的列引用重映射后，保持根输出槽发布完整候选。不能直接把减少了列数的 Aggregate 合入原有 Group，也不另外实现一套聚合表达式相等判断。

原始及既有函数/上下文候选继续保留，同一 Job、Memo、current/baseline、CostContext 和固定配方流程消费新候选。显式匹配且需要独立求值的节点不复制；标准 volatile 标量输入可保持在原输入 Group，不新增发生身份豁免。聚合函数自身的 VOLATILE 与其余需要独立求值的改写仍须完成原定 Task 8 范围，不以本切片关闭。

## 有界执行与无变化结果

原生 CommonAggregateOptimizer 增加默认空的检查点，以及跨投影/集合操作作用域传播的 WasChanged。检查点覆盖原生遍历、聚合消除及列引用重映射，消费同一查询/阶段/规则预算；局部工作限额停止后不发布半成品，阶段暂停时同一绑定可继续使用私有片段。中断及原生错误继续传播。

只有原生消除实际删除状态时才捕获、发布候选。初次相邻回归发现旧 partial aggregate 测试多了一条无变化记录；引入变更标志后，原有严格成员数、候选数及再次探索不变的断言未修改并通过。没有为通过旧测试禁用新规则或放宽计数。

## 公共聚合跨阶段恢复

- `[cbo_common_resume]` 的宽查询包含 64 对 AVG 和 COUNT。原先在同一搜索中重复设置
  63、64、65 单位的 STOP_SEARCH，三档都在 128 个阶段后仍未完成。原有的局部限额后重建搜索
  不能验证这种暂停与恢复。
- 单输入规则复用聚合统计和函数重写的片段复制、形状验证、捕获及发布流程。
  原生和 CBO 共用表达式哈希与相等判断，按首次出现顺序保留聚合，易变调用分别保留。
  保留项最多交换一次，最后统一截短，消除逐项删除导致的反复数组搬移。
  暂停期间表达式表只引用同一私有片段内保留的对象，完成去重后释放索引。
- 只有紧邻聚合的投影直接使用聚合列。保存该投影的输出位置和表达式遍历栈，
  以免重入时把已经从槽 2 移到槽 1 的列再次移到槽 0。逐检查点用例刻意构造此映射，
  对照原生连续遍历的工作数，关闭后续优化后执行得到 4、4、9。
- 宽查询要求三档均在 128 阶段内完成，不超当期工作上限，首次发布前 Memo 版本不变。
  提取时也选择下层投影组的去重候选。只指定根表达式时，下层代表仍可保留原来的 192 个 COUNT。
  对照连续去重的 65 个 COUNT 和 SUM 数量，检查根绑定、槽位映射以及全部 128 列的类型和值。
- 59 项定向测试、600 项相邻回归及 4 项原生 SQL 检查均通过，无跳过。72 条宽聚合计划记录与基线逐字节一致。
- 此处验证候选可达性和执行语义。成本胜出、分支输入、其他规则的复制和超时响应仍单独验收。

## 运行验证

- 定向及相邻 39/39、0 跳过。十二组完整原生/候选对照覆盖 FILTER、DISTINCT、collation、分组 NULL、空输入、LIST 不同排序、FIRST、输入 Filter 和重复输出别名；类型与完整元组一致，不能合并的状态保留。
- 真实 SearchEngine 同时比较原始及替代 CostContext，验证 current/baseline、有限成本和已产生候选中的最小成本。新共享候选以 NativePlanSelection/NativePhysicalPlanBuilder 构造，每个可行固定图用真实 Executor 执行两次；显式检查实际 Ungrouped 内核的向量只有一个 COUNT 和一个 SUM。不是用重规划 SQL 代替固定图执行，也未声称测得性能提升。
- 十种独立/禁用/冻结/零预算策略、四档局部额度 32/128/512/2048、同一累计查询预算恢复、真实检查点 100 中断与新实例恢复通过。volatile 标量输入在原生阳性执行后 currval=5，生成不求值，候选执行后 currval=10，结果分别 avg=3/8、count=5。
- 公共矩阵扩至六形态 × 两预算：12 次实际完整 Planner/Can/Should/CBO 构造和 24 次正常 PREPARE/Execute，保留表查询原生重绑定。SQL 文件补充 NULL 分组及重复输出槽，普通、disable_optimizer、warnings_as_errors、verify_serializer 各 1/1、0 跳过。
- 完整 CBO 648/648、0 跳过，150 秒。共享原生聚合及公共聚合位置消费者/AVG 盈利性默认 SQL 范围 206 通过、3 条件跳过，60 秒；两个 longdouble、一个 TPCH 跳过不计通过。
- 最终 SQL/配置门冻结 735 源码/测试/配置、8 运行、26 参考文件。相邻 C++ 门的 733 份源码与此一致，新增两份未修改的优化器 SQL 文件仅扩展验收范围。原有 42 文件字节保持，另一个头文件的用户差异经既有三次合并仍可逆向恢复。

## 未完成门与后续

原冗余排序文件在开发 CBO 配置下整份通过。原 DISTINCT 门仍 21 通过、2 个计划断言失败：`distinct_aggregate_rewrite.test:36`、`distinct_ungrouped_filter_plan.test:13`，失败后的其余语句未全部验证。

新增开发 CBO 配置审计发现 `avg_rewrite_profitability.test:38` 的 grouped AVG+SUM 计划断言失败，实际仍选 AVG+SUM；默认原生文件通过。该配置此前不是本切片的绿色基线，不把它称为已证明的新回归或宣称已经解决。下一步须检查真实候选、成本与固定执行，区分覆盖缺口和模型/选择差异，不能强选 RBO 胜者；后续语句仍未全部验证。

COUNT(v) 与 COUNT(*) 的非空统计规范化已有后续切片（见文末）；递归回调预算/取消、其余统计准备、未使用状态清理、完整函数/类型/策略及其余上下文继续开放。LIST 原生函数改写会生成 COUNT helper，本切片只将重复 helper 合为一个，不把未使用状态当成已经移除。其他族/入口、全部规则、旧接口退出及完整 A6 的穷举/剪枝、产品/资源/并行/取消/重绑定/恢复、真实资源/成本/留出校准和最终独立审查均不缩减。

## 远程集成

功能提交 `2e6c7c84d7a` 首次 push 因远程前进而拒绝，随后正常合并 `6a9bd2afe54`，无冲突。远程十四条路径仅涉及 Rocks base 回收/生成策略及存储文档；后端 OFF，ninja 未含 Rocks 源码/测试。合并后 735/8/26 及原有用户工作保持身份完全一致，未机械重建/重跑，也不把未运行的 Rocks 测试计通过。见[集成记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_common_aggregate_v1/integration.json)。

再次 push 时远程前进到 `ce337f1b591`，已正常合并：十二条路径仅含 Rocks 表选项实现/测试及存储文档，新增 Rocks SQL 未执行且不计通过。后端仍 OFF，全部活跃及用户工作身份再次完全一致；集成记录保留两次合并的各自范围。

后续[AVG+SUM 成本审计](gporca_alignment_a5_avg_sum_cost_audit.md)已确认该共享候选实际存在于定价上下文、固定执行正确；当前成本仍选原始方案，不能再把第 38 行简单归因为没有共享候选。该成本审计纪元完整 CBO 649/649，仅新增诊断测试，生产模型未改。

后续[COUNT 统计规范化与状态共享](gporca_alignment_a5_count_statistics.md)已通过：非空事实经原生回调生成 COUNTstar 逻辑候选，再由本规则共享状态。该 COUNT 功能纪元完整 CBO 654/654；[递归统计表达式 checkpoint 后续切片](gporca_alignment_a5_count_statistics_bounds.md)已验证，当前完整 CBO 655/655，未使用状态及完整族/规则/入口/A6 范围不变。

后续[未使用聚合状态切片](gporca_alignment_a5_unused_aggregate.md)已将上述 LIST 的 COUNT helper 从实际固定候选中移除，单 LIST/零 COUNT 与 volatile 同图重复执行通过；当前完整 CBO 663/663。其他上下文及完整列裁剪/聚合族仍开放。
