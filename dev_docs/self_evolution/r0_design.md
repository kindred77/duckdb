# R0 架构审计与详细设计评审稿

[阶段检查点](implementation_plan.md#产品架构重构) · [目标依赖图及验收](architecture_refactoring.md) · [逐文件迁移表](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/self_evolution/r0_inventory.csv)

以 `ebd6e8bbfd2` 为冻结点。建议先解决产品构建的所有权，再迁移调用契约、构图和发现。评审范围为 R1–R4 的实现边界，R5–R9 只约定依赖和退出条件。

## 审计范围与迁移规则

清单含 81 个专项文件及 42 个外部接入文件，覆盖 `src`、`extension/parquet`、`test` 中直接引用 selfevol 的位置。symbols 为声明与限定调用索引，包含引用的宿主类型，不能据此推断所有权。dependencies 只列专项公共头直接引用。target 为保留主体路径，拆出部分见 action 和下表。test 为首选测试入口，具体覆盖须在迁移时确认。direct_test_includes 单独记录直接包含该公共头的专项测试翻译单元，空白不排除间接引用。条件编译、隐藏标签及业务数据前置条件均可能阻止实际执行。

每行以原文件所属提交为回退点。先引入新接口并让同一测试覆盖两条路径，切换全部消费者后检查符号引用及非 unity 链接，差分与资源验证均通过才能删除旧入口。失败时回退整个切片，保留原调用方，不同时发布两个版本。宿主和测试保留原路径；外部 CBO 接点只做类型适配，不改变成本资格。

### 当前模块依赖与删除时点

```mermaid
flowchart LR
  catalog --> compiler & feedback & maintenance & runtime
  maintenance --> catalog & compiler & program & runtime
  compiler --> maintenance & program & runtime
  runtime --> compiler & feedback & program
  feedback --> runtime & program
  lowering --> program
```

| 现有耦合 | 迁移后的所有者与生命周期 | 消除阶段 |
|---|---|---|
| FilterBinding 同时暴露 Lower、LowerScan、MatchText | lowering/filter_lowering 读取绑定表达式，runtime/text_match 只借本批 Vector，program 保留值描述 | R3 拆出构图，R6 清理布局适配 |
| ProjectionLowering、ProjectionBinding::Graph、ProjectionExperiment::ReferenceExpression 共用执行文件 | lowering/projection_lowering 持有构图临时状态，evaluation/projection_reference 独立生成原生表达式，执行只借绑定 | R3 |
| FilterObservation、ProjectionObservation 依赖执行分类，执行又引用观测 | integration 传递事实，线程局部记录，Finalize 有界合并，Discovery 读取封闭窗口 | R4 |
| 编译器消费 set_cost 和运行时声明，运行时引用 compiled_filter | R2 把共享输入和入口声明放在 kernel，R5 把集合表示参数作为编译请求值，成本模型留在 evaluation | R5，旧执行适配 R6 删除 |
| KernelLease 继承 FilterKernel，目录管理编译、观测和复查 | 租约组合持有不可变版本，AutomaticMaintenance 移至 maintenance，KernelCatalog 按实例只拥有版本表及预算 | R2 引入组合，R7 删除旧转发 |
| 测试包持有生产源清单、worker 及 LLVM 开关 | src/selfevol 管理实现目标和平台探测，测试只持有样例和断言 | R1 |

## R1 构建决策

保留现有 duckdb_selfevol 进入引擎，按实际依赖拆出无 LLVM 的参考与试探目标、可选编译与维护目标。先把互相依赖的旧实现保留在同一内部目标内，逐项消除上表中的边。每个翻译单元只归属一个目标。测试通过宿主导出接口或链接独立实现目标消费，禁止重复链接已进入宿主的对象。worker 保持独立可执行文件，避免将 LLVM C++ 依赖传给宿主公共头。

沿用 SELFEVOL_LLVM_INCLUDE_DIR 和 SELFEVOL_LLVM_LIBRARY，两者都空时关闭，单边或无效配置报错。Linux LLVM 19 且具备 JITLink 头时单独验证隔离 worker。检查无测试构建、测试加载、非 unity 和缺库负例，核对编译命令、对象归属、Windows 导出符号和动态依赖。将清单的现有反向边按文件列为临时例外，新增边在构建检查中拒绝。目标链接、头引用、回调方向分别核查，禁止通过前置声明掩盖反向调用。

## R2–R4 接口草案

下列签名表达边界，优先沿用 ProgramBuilder、FilterBinding、OpportunityDiscovery 等现有实现。按模块分别声明，不引入统一虚基类。

```cpp
// suboperator
RuleResult CheckSignature(SuboperatorType op, const OperatorSignature &signature);
// program
VerifyResult Verify(const Program &program);
// lowering
LowerResult LowerFilter(const Expression &predicate);
LowerResult LowerProjection(const vector<unique_ptr<Expression>> &expressions);
// kernel
using FilterEntry = KernelStatus (*)(const FilterInput &, FilterOutput &);
using ProjectionEntry = KernelStatus (*)(const ProjectionInput &, ProjectionOutput &);
// feedback
void Record(ObservationBuffer &local, const BatchFacts &batch);
// discovery
OpportunityReport RankFilters(const FilterWindow &window, const FilterForecast &forecast);
std::optional<idx_t> RankProjection(const ProjectionWindow &window);
```

- **R2**　SuboperatorType 与签名规则下沉至 suboperator，IUId 与图拓扑留给 program。签名只含类型、参数和效果，Verify 检查定义先于使用、输出、状态和规则。先以非法 IU、NULL、数值溢出、重绑定和指纹碰撞为拒绝样例。FilterEntry 写选择和计数，ProjectionEntry 写暂存列。TryHeads、TryDirect 归 JoinProbe，TryCount 归计数入口。目录返回带版本 owner 的类型化句柄，调用期间不得脱离 owner 缓存裸入口。
- **R3**　LowerResult 成功时拥有经验证图与独立的列槽和常量绑定，失败时只返回有限原因码。共享 ExpressionLowering 负责引用、常量和类型转换，族级入口处理谓词真值或多输出次序。禁止跨有副作用、可能抛错的分支提前求值。对同一表达式比较旧新图、绑定、拒绝原因与原生结果，无法表示时保留原生表达式。
- **R4**　BatchFacts 只含模式标识、版本、批次行数、合格行数、命中、计时有效位、耗时和拒绝原因。关闭时不创建缓冲。执行线程只写局部对象，按现有预算取样，完成后一次归并，取消丢弃未完成批。实例窗口封闭后只读，排名下标只在该窗口内有效。保留 FilterForecast 的净省区间。投影排除无图、REGION、截断、已专用、执行不足两次或合格耗时为零的项，按合格耗时取最大，同分沿用首项。缺图仍可统计缺口。

### 两条时序与失败边界

| 路径 | 正常执行 | 失败与释放 |
|---|---|---|
| PhysicalFilter | LowerFilter → 计划许可 → 获取版本 → 检查输入 → 私有选择向量 → 提交命中数 → Record → Finalize | 无匹配或调用前拒绝走原生；验证选择顺序、空批、全 NULL、零命中。SQL 异常原样传播，不二次执行 |
| PhysicalProjection | LowerProjection → 校验列槽与版本 → 借用输入 → 暂存全部输出 → 批成功后交付 → Finalize → 排名 | 布局拒绝时丢弃暂存并安全回退；后列抛错不得交付前列。字符串保留 heap owner，取消释放局部缓冲和租约 |

两条路径均由宿主调度。无版本时原生执行仍可贡献观测。维护在窗口关闭后消费发现结果，验证失败不替换现有版本，退役不撤销已发租约。含状态写入的连接与聚合不得复用无状态重试约定。

## 能力与回归矩阵

| 族 | 当前表示与执行 | 观测、维护与回退 | 首批差分入口 |
|---|---|---|---|
| Filter | FilterBinding、Program、选择向量，含固定与编译路径 | FilterObservation、集合竞争，未准入保持原生 | typed_filter、physical_filter_observation、set_competition |
| Projection | 内嵌 Lowering，专用与 Region 输出 | ProjectionObservation、按族维护，拒绝后原生投影 | projection_observation、experimental_projection、fusion |
| 聚合 | GROUP_SUM、GROUP_COUNT 与宿主聚合状态 | 限定分组和摘要族，未匹配沿用宿主状态 | aggregate_experiment、checked_cast |
| 连接 | 专用目录及输入回调，尚无通用哈希状态图 | 限定直接连接与键布局，拒绝走宿主探测 | checked_cast、observed_maintenance |
| 排序与窗口 | 宿主排序、TopN、排名及切片专用入口 | 已登记族按窗口复查，其余原生排序 | aggregate_experiment、observed_maintenance |
| 扫描及页 | LowerScan、Parquet 列与字典解码 | 编译扫描与两个宿主页族分账，未启用原生读取 | workload_inventory、checked_cast |

维护族逐项以冻结点的 [MaintenanceFamily](../../src/include/duckdb/selfevol/catalog/kernel_catalog.hpp) 除 COUNT 外的枚举和 [adaptive_pages](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/self_evolution/adaptive_pages.csv) 两族为准。上述测试为迁移入口，历史实验不代表默认产品发布。

### 冻结证据

沿用[交接输入及复算命令](handoff.md)中的七份 Parquet 摘要和 778 份 SQL 摘要。Linux Release LLVM 19 旧证据只作历史参照。原生 planner 关闭 CBO，按族复用历史线程和预算，独立记录 CBO 实验。冻结文件 SHA-256 如下。

| 文件 | 摘要 |
|---|---|
| stage_account.csv | b8cf60595bc9d55b6baa3a5ce75d8ab4693de9b0e5d3942d924508dc035250e7 |
| automatic_windows.csv | b8e341f4f13f9b498e3855f0e30c7531b7adeed5228c55f6146d62a026d722ab |
| adaptive_pages.csv | 69362548e91d2871cdb43e3287f7a0a8d91c6288f8cc6c14a8fbd61e4b5cc9f3 |

台账复核 778 个不同编号，完整结构 773、实测 695、双轮命中 691、通过 562。Windows 与 Linux 当前源码的开启、关闭构建和性能均未实测。R1 在改动前记录原生构建配置与产物身份，R4 以同机冻结窗口重放排名，比较关闭、仅观测、启用执行三组的时间与分配。无法复现的输入单列，禁止将测试提前返回计为通过。
