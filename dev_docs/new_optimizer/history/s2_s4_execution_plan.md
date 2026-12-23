# S2–S4 执行切片

**目标：** 完成 `implementation_plan.md` 中 S2、S3、S4 的全部工作包和退出门；先关闭 S1 本机回归。

**依据：** `design.md`、`interface_contracts.md`、`rule_inventory.md`、`physical_capabilities.md`。本文细化施工顺序，不变更这些文档的范围和语义。

**执行：** 使用 executing-plans 与 test-driven-development。进展、决定、命令、失败及验收证据写入 `acceptance/s1_s4_progress.md` 和各阶段验收记录。保持 C++17、DuckDB 原生表达式/算子/元数据及最终 PhysicalPlan 边界。

## 前置门

- [x] S1：本机新构建、专项和默认回归完成；历史三个异常逐项有结论，见 `acceptance/artifacts/s1_linux/verification.json`。
- [x] 参考来源：当前 Linux 根的 56 项文件及许可证据已核实（`acceptance/artifacts/gporca_linux/README.md`）；目前无 ORCA 衍生产品代码，后续实际迁入仍逐文件登记。

## S2.1：原生候选与匹配边界

**文件：** `cbo/rule_registry.hpp/.cpp`、`cbo/native_rule_adapter.hpp/.cpp`、必要的 `cbo/memo` / `native_operator_view` 扩展；测试 `test/optimizer/cbo_rules.cpp`。

- [x] 先写匹配与候选提交测试：零/多子节点、同子组多表达式的绑定笛卡尔积、无匹配、组别名及列置换；与手工穷举集合比较。
- [x] 规则用稳定 RuleId、类别、原生节点/能力谓词、开关和明确的输出映射注册；关系匹配以表达式/子组 ID 返回只读绑定，不引入 ORCA pattern operator。
- [x] 候选 sink 使用原生局部快照、子组、目标组、映射、来源与失效范围提交；复用原输入边界的稳定组身份，不能重新导入扫描而制造新 occurrence。
- [x] 旧规则仅接收独占的匹配片段；提交后不能修改 Memo。适配层显式跟踪片段边界，禁止每个绑定展开整棵查询计划。
- [x] 原方案与变换方案共存；类型、作用域、occurrence、列映射与合并失败回滚均有测试。
- [x] 运行测试观察 RED，实施后运行 GREEN 和 `[cbo]` 回归，记录实际计数。

## S2.2：有界单线程调度

**文件：** `cbo/search_scheduler.hpp/.cpp`；测试 `test/optimizer/cbo_scheduler.cpp`。

- [x] 先写父子依赖、重复入队、唤醒、late insertion、组合并后重触发、循环和确定性测试。
- [x] 查询级工作预算覆盖匹配绑定、生成尝试、候选插入及后续上下文扩展；mandatory 工作独立计数，可选工作不因子任务重置。
- [x] 调度任务分类覆盖 Explore/Implement，并为 S3 的 Optimize/Enforce/Extract 保留明确状态合同；不按哈希遍历顺序决定胜负。
- [x] 所有可能持续枚举的循环检查中断及预算；取消/OOM/内部错误保留原生异常，不能伪装超预算。
- [x] 测试零预算、恰好耗尽、反复调度终止、规则关闭、查询间隔离与真实 DuckDB 取消传播，观察 RED→GREEN。

## S2.3：首批 DuckDB 规则

**文件：** 原生适配器、`expression_rewriter`、`partial_aggregate_pushdown`、`join_order` 的必要公共接口；SQL 测试 `test/optimizer/cbo/rule_semantics.test`。

- [x] 在独占输入上接入现有标量 matcher/规范化及必需 lowering；保留禁用选项和 secure view 分析先后顺序。
- [x] 为 aggregate/order/limit 等后续最小范围补齐节点级快照 traits；字段复制、语义等价/hash、表达式枚举和输入映射一起验证，不能只让 Capture 接受类型。
- [x] 拆出 partial aggregate 现有合法性与生成能力，经验收益阈值交由候选成本比较；不关闭类型、NULL、异常或副作用限制。
- [x] 复用现有 Join 查询图/合法重排机制提交多个候选，不将旧 DP 的唯一胜者冒充完整搜索。
- [x] SQL 对拍覆盖 NULL、重复行、嵌套值、collation、自连接、相关引用、volatile/可抛错表达式和函数身份；断言关闭规则行为。
- [x] 验收：至少两种合法形态并存；候选 sink、调度、取消及预算全部有运行证据，写 `acceptance/s2_rules_search.md`。

## S3.1：属性与只读统计

**文件：** `cbo/properties.hpp/.cpp`、`cbo/statistics_provider.hpp/.cpp`；测试 `test/optimizer/cbo_properties.cpp`。

- [x] 先测试 required/derived/satisfies/enforce，包含输出列/类型、ASC/DESC/NULL/collation、相关性、重扫、local/global 范围与 hosts/workers 区分。
- [x] 从现有 DuckDB 统计来源及估算服务提取只读接口；禁止在共享快照上调用会改树的 StatisticsPropagator，也不在规划期全表扫描。
- [x] 查询拥有统计数据及版本；测试未知/过期统计、NDV 未知不当零、事务可见性、参数重绑定和缓存失效。
- [x] 无真实远端运行时的 distribution enforcer 明确不可执行；H>1 只作标注清楚的框架测试。

## S3.2：成本与上下文搜索

**文件：** `cbo/cost_model.hpp/.cpp`、`cbo/search_engine.hpp/.cpp`；测试 `test/optimizer/cbo_cost_search.cpp`。

- [x] 先写同组 Any/ordered 的不同胜者、不同相关/统计/能力/资源版本隔离，以及固定 child selection 测试。
- [x] 使用非负单调成本，显式记录 global/local rows、width、CPU/bytes、build/probe、组状态、内存/线程与子成本；不迁入 GPDB 系数和隐式 segments 缩放。
- [x] BestPlan 固定完整子上下文与实现；同成本采用确定性 tie-break，缓存/合并/新增候选后失效正确。
- [x] 只启用有依据的下界剪枝；用手工小空间穷举对照开/关剪枝及最优解，覆盖未知统计和资源拒绝。
- [x] 以显式可行候选验证 incumbent 生命周期；预算耗尽有计划与无可行计划分别测试，真实取消和内部错误独立传播。
- [x] 写 `acceptance/s3_properties_cost.md`；人工成本排序只验搜索，不能据此宣称实际执行性能收益。

## S4.1：原生实现候选与最终构造

**文件：** `cbo/physical_candidate.hpp/.cpp`、`execution/native_physical_plan_builder.hpp`、`execution/physical_plan/native_physical_plan_builder.cpp`，以及现有 `plan_get` / `plan_comparison_join` / `plan_aggregate` / order/limit 构造服务；测试 `test/optimizer/cbo_physical_builder.cpp`。

- [x] 先测试能力合法性、子要求/派生属性、固定 child selection 与实际物理算法/输入方向一致。
- [x] 支持 scan/filter/projection、合法 inner comparison join、一类已有聚合变换、必要 order/limit；扫描允许显式登记的原生 adaptive 策略，其全部分支属性和成本均须成立。
- [x] Implementation 只保存 ID、不可变构造参数、子请求、属性/成本与 recipe；最终选择前不分配带具体 children 的 PhysicalOperator。
- [x] builder 使用一个原生 PhysicalPlan/Arena、列布局、引用解析、projection map、依赖和析构归属；复用固定构造服务，不能回到旧算法选择分支。
- [x] 保留 root Verify、debug vector wrapper 和 repeatability 记录；构造后销毁 Memo/Binder 借用，重复执行与释放测试通过。

## S4.2：统一入口与可执行验收

**文件：** `cbo/cost_based_optimizer.hpp/.cpp`、受控开发入口及原生规划调用点；SQL 测试 `physical_selection.test`、`aggregate_alternatives.test`。

- [x] 实现 `CostBasedOptimizer(Binder &, ClientContext &)`，输入合法原生绑定树，直接返回完整原生 PhysicalPlan；未覆盖输入在进入路径前明确选择旧入口或报告能力限制。
- [x] 每个支持节点登记有界保守 recipe，先建立 executable incumbent，再展开可选搜索；测试零预算、有/无 incumbent、seed 不可行及取消。
- [x] 逻辑诊断使用同一搜索胜者，只抽取原生逻辑表示，不实例化或执行候选以获得 EXPLAIN。
- [x] SQL 对拍覆盖多数据规模/选择率、结果列名/类型/布局、NULL/重复行/嵌套值、排序与重复执行；聚合原位置/下推以及物理实现组合参与联合竞争，实际方案与 BestPlan 相符。
- [x] 保存规划/执行时间、候选/上下文规模和内存记录，记录未覆盖范围，写 `acceptance/s4_native_physical.md`。
- [x] 完成阶段回归、格式化、依赖审计和整体独立代码审查；逐项核对原实施方案退出门后才标记 S4 完成。

最终S4证据：acceptance/artifacts/s4/review_final_verification.json（passed）与acceptance/s4_native_physical.md。S5–S7未实施，默认开关保持关闭。
