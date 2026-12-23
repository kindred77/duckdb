# GPORCA 核心框架对齐与优先级

- 更新：2026-12-23。
- 状态：**A0–A4、A5.1–A5.5 已验收**。早期核心和独立 review 见 [A4 审计](gporca_alignment_a4_audit.md)及[修复](gporca_alignment_a4_review.md)，阶段策略见 [A5.5 逐项审计](gporca_alignment_a5_5_audit.md)。历史[量词 MARK 集成纪元](gporca_alignment_a5_4_quantified_mark.md)完整 CBO **624/624、0 跳过**，只证明对应纪元覆盖范围。A5.4 已按逐项审计关闭。新增 [A5.6 表达式与子计划共享](gporca_alignment_a5_6_expression_sharing.md)、全产品族迁移和 A6 尚未完成，整体顺序仍为 A5 → A6 → A7。
- 用户方向：GPORCA 的设计和实现已经过长期生产考验；尽量对齐其职责、状态机、所有权及调用流程，沿用 DuckDB 风格和原生能力，不原样搬入全部依赖。
- 关联：[设计](design.md)、[机制映射](migration_map.md)、[历史实施方案](implementation_plan.md)、[S5/S6 产品待办](s5_s6_execution_plan.md)。

## 1. 决策与适用范围

**长期对齐原则：以 GPORCA 经长期生产验证的设计和实现为默认基准。** 每个修复先核对实际参考类、方法、状态与依赖，再决定 DuckDB 适配；确有执行模型或原生接口差异时，记录偏离原因、合同和验证证据。类名相似、局部测试通过或新增缓存均不足以证明对齐。短期修复已有收益但根因未解的事项继续待办，按根本职责和流程修复后才能关闭。

采用“保留参考核心职责、状态机和主要调用流程，以 DuckDB 原生能力替换语义及基础设施依赖”的路线。首批原生路径的搜索核心已按该路线调整；完成依据是实际状态、所有权、调用和执行回归。

对齐对象包括 `CMemo`、`CGroup`、`CGroupExpression`、`CBinding`、`CEngine`、`CJob*`、`CScheduler`、`COptimizationContext`、`CCostContext` 及属性请求/推导的协作方式。允许遵循 DuckDB 命名风格，但须保留清楚的类、方法和状态对应关系。优先对齐主 Job 调度路径；参考代码也存在递归优化路径，不能将任一高层阶段顺序当作完整的框架等价证明。

DuckDB 的 Catalog、类型、函数、表达式、逻辑算子、最终物理执行算子、基础统计来源和执行能力继续作为权威。首批具体规则沿用 DuckDB；不引入 ORCA operator 层次、MD、DXL、GPDB 成本系数或完整 GPOS。框架对象和搜索描述可以新增，不建立第二套 SQL 语义。

本文件的 `A0`–`A7` 是框架对齐工作包编号。当前执行顺序统一由第 3 节阶段表规定，历史切片中的“下一步”仅描述当时纪元。表中优先级只描述这些工作包的先后，与既有 P0–P4 产品验收编号分别管理；原产品待办仍有效。后续实施顺序以本文件为准，历史 GREEN 仍只证明对应源码纪元和验收范围，不能自动证明新框架已通过。

## 2. 当前差异与资产处置

| 部分 | 当前实现 | 处置 |
| --- | --- | --- |
| Memo | 逻辑/物理表达式进入统一存储；Group 持有成员和按搜索会话隔离的请求注册，Binding 使用持久游标；逻辑表达式保存首次变换来源，搜索/抽取引用物理 ID | 首批状态、实现变换 Job 和上下文归属已验收；后续迁移保持同一核心 |
| 搜索 | 请求按阶段隔离；OptimizationContext 持有生命周期、胜者及 CostContext 定价记录；frontier 按完整统计对安全淘汰，首批算子的 finalize 消费固定子选择 | 已接纳范围的固定子统计与定价合同已验收；继续全族覆盖和模式/工作量根因修复，旧步进器和生产回调调度保持删除 |
| 调度 | Main、探索/实现/优化 Job 共享依赖队列并可追踪等待/恢复；阶段身份/隔离已接入 | A5.2–A5.5 基础合同已验收；当前优先对齐初始探索与晚到绑定收尾，消除全局版本驱动的重复 Job；保留单线程调度 |
| 属性与统计 | CostContext 拥有固定子选择、完整 current/baseline 及定价输入；Expression 检查属性后请求 enforcer | 全算子及相关/CTE 估计器能力继续按 A5 迁移，不伪造支持 |
| 原生接入 | 原生规则、绑定保护、能力检查、固定物理构造已有实现 | 复用语义与构造能力；当前优先统一 Memo 性质读取、减轻树往返适配，保留 exploration/implementation/extraction 边界 |
| 证据 | SQL、框架单测、固定候选执行及成本测量已有积累 | 保留历史材料；迁移后按新源码身份复验，增加框架流程证据 |

物理表达式进入 Memo 指优化描述进入 Memo，不是共享或反复改写带运行时状态的 `PhysicalOperator`。列映射、出现身份、volatile/副作用、所有权和资源合法性保护必须保留。TopKey/partition 等规则专有证明应通过原生适配接口提交，避免继续扩散到通用搜索核心。

## 3. 按优先级排列的工作包

### 当前剩余事项的统一执行顺序

**2026-12-23 执行边界**　#1、#2 已复核范围及 #8 受控搜索对照（19/19）只随相关代码变化或新反例重开。
#6 已复核 65 个调用点。第 35 项投影融合、第 75 行与等价键估算保留原验收条件。
#7 沿用 E6–E8 既有证据边界。停止逐个试验复制与序列化辅助函数。
新分支只在有功能缺陷、稳定性风险或显著性能收益证据时启动，先记录复现、投入上限和关闭条件。

[Recipes R0–R6](../cbo_remove_recipes/r6_acceptance.md) 已验收。下表只列未完成工作。“旧序”指含 Recipes 的上一版第 2–10 项，便于追踪此前的第 2–6 项。详细步骤见 [Task 8–10](gporca_alignment_a5_a6_plan.md) 和 [A5.6 实施及验收方案](gporca_alignment_a5_6_expression_sharing.md)。A0–A4、A5.1–A5.5 的既有结论及 P0–P4 产品门保留。

**2026-12-18 两项收尾工作结束。** 统计接口批次已推送 `f8638efe13c`，72 条规划对照只有必需工作量下降。
[一次性归因结果](gporca_alignment_a5_6_cse_planning_work.md#接口统一与短查询归因结论)显示短串与单行过滤的规划增量分别为 0.281–0.289 和 0.447–0.458 ms，均低于预警线。长串聚合三轮中两次规划预警转第 9 项，保留第 3 项定价证据。停止采样及主动寻找复制优化。未证明整体 A5.6 或 A6 通过。

### 当前阶段与关闭条件

按[目标聚焦与专项收敛](../agents/AGENTS.md#目标聚焦与专项收敛)执行。独立提交树 Linux 回归已通过。当前按 #4、#6 核对未决产品门。下表是唯一执行顺序，编号沿用原表。
总目标是以 GPORCA 的职责、状态机和流程完成原生 CBO 迁移。以[实施计划 Task 8–10](gporca_alignment_a5_a6_plan.md)、
[S5 覆盖矩阵](acceptance/s5_coverage_matrix.md)和[S5/S6 产品门](s5_s6_execution_plan.md)为准，保留 A5.6、A6、A7 全部承诺。
所有适用项有对应源码和验证证据、旧路径退出、独立提交树及平台审查通过后收口。默认切换不在范围内。

**阶段复盘（截至 1a887e4cfd8）**　相对 7159fd1c882，实施计划已勾选项 208 → 229，未勾选项 28 → 28。
这是清单变化。Q16 已在原 300000 预算下通过两种剪枝模式，短查询归因见上，近期短尾批对照未给出新的端到端收益或误选证据。
当时的 12 处 AVG 计划差异已[完成固定执行归因](gporca_alignment_a5_avg_sum_cost_audit.md#剩余原始-avg-计划的固定执行核查)，原计划断言未通过。TopKey 取消恢复仍随最终版本集成复验。

**在途处置完成（cc28f5aa79a）**　暂停前的五文件试验在三层构建端按层记录循环，15 项定向测试通过。
新增 SQL 只检查强选自适应方案的大偏移估算，没有测得执行收益、误选或资源越界。单读者窗口的前缀影响复制工作和读写量，
缓冲池另按向量容量计，受限去重也消费前缀。现有证据不足以为罕见形态增加每个批次段的层级存储、遍历和维护成本。
已撤出本轮五文件改动，核对原工作区差异逐字节一致。保留 #4 影响核查，若出现可复现误选、准入风险或高频热点再取证。
此试验不计入当前源码验收。

**#1 [闭包复核](gporca_alignment_a6_exploration_lifecycle_audit.md#恢复后的闭包复核)**　131 项框架及两项定向检查通过，DISTINCT 23 份通过。
AVG 第 38 行仍失败，两种候选都已定价和执行。保留 #5/#9 原门，暂不扩大探索组合。当前核查 #2 的绑定、属性和统计来源。Join 已统一片段准备入口，恢复时拒绝更改节点或深度上限。
组事实与固定统计来源已核查，修复仅有输出布局的别名被当作原始声明读取的问题。

**#2 [局部准备对照](gporca_alignment_a6_column_locality.md#局部准备与全区域列生命周期对照)**　九例完整列生命周期分析没有补出新成员，
含过滤和恢复控制的 98 项通过。局部接口核查结束，全候选域仍随 #6/#8 回核。随后核查 #4。

**#4 [固定分组输入的验收](gporca_alignment_a6_cte_admission.md#固定分组输入的验收)**
H=1 原 16777216 行留出已选共享，实测两路直接。仅独立分组输入固定交付，其他路径保留回退。
早期[峰值复核](gporca_alignment_a6_cte_admission.md#调度回退与峰值复核)保留作历史对照。
本轮 1360 项 CBO 和三份环回归通过，转回 #6 物理实现矩阵。

**2026-12-22 当前主线转入 #9 规划性能验收**　[同版结果](#同版小语料预警)中 11 例有 8 例规划越门，
q03、q04、q11 分别耗时 48.23、32.51、47.94 ms。复用 S0 夹具和温控入口，先做一轮三例
EXPLAIN 的 CPU 采样。现有工作计数不区分函数耗时，本机 perf 不可用，临时用进程计时器采样指令地址。
仅对可归因的公共热点验证一条通用改进路线，保留候选、预算、结果及资源门。无明确收益则记录上限并转向
其余产品门。排除重做复制归因、扩大特殊键组合和单纯计划显示对齐。#6 [递归键缺口](gporca_alignment_a5_family_audit.md#递归-cte)
仍按原断言跟踪，出现错误结果或资源安全问题优先处理。总体退出条件及下表依赖不变。

**#6 算子与入口迁移记录**。#1、#2 的全域证据随 #8 补齐，#4 未决项不阻塞独立算子。
已核对 65 个内置调用点并统一准入注册，范围连接已接[分段归并](gporca_alignment_a5_family_audit.md#范围连接的分段归并)。
[双范围 IEJoin](gporca_alignment_a5_family_audit.md#双范围-iejoin) 已接入竞争。
[分块嵌套循环](gporca_alignment_a5_family_audit.md#分块嵌套循环)支持部分比较连接和 ANY，已共用[OR 拆分资格](gporca_alignment_a5_family_audit.md#or-拆分资格与剩余谓词)。
[哈希剩余谓词](gporca_alignment_a5_family_audit.md#等值键与哈希剩余谓词)已接入。[列键 OR 拆分](gporca_alignment_a5_family_audit.md#or-拆分候选与自动准入)已在直接入口竞争，因短查询退化保留原生自动路由，#9 复核。
[POSITIONAL JOIN](gporca_alignment_a5_family_audit.md#位置连接) 已接直接扫描和右侧物化。[ASOF](gporca_alignment_a5_family_audit.md#asof-连接) 已接统计、排序与 INNER、LEFT 反转循环竞争，额外谓词只走循环，SEMI、ANTI 已核对普通比较连接降级，[Delim](gporca_alignment_a5_family_audit.md#delim-连接) 已接去重统计、哈希连接与作用域内扫描，已核对多扫描、LATERAL range 和翻转重放，[Deliminator](gporca_alignment_a5_family_audit.md#deliminator-规则) 已接完整消除候选，[递归 CTE](gporca_alignment_a5_family_audit.md#递归-cte) 已接 Memo 作用域、逻辑提取与迭代统计，普通与 USING KEY 两种 UNION 模式均已接成本、候选及固定构造并验证同图重放，已验证去相关后的 LATERAL 递归隔离，[CHUNK_GET](gporca_alignment_a5_family_audit.md#列数据扫描) 已接持有型输入和重复扫描，[PIVOT](gporca_alignment_a5_family_audit.md#透视表) 已验证过滤聚合及列表聚合两条路径，[安全视图](gporca_alignment_a5_family_audit.md#安全视图)已验证统计隔离和固定执行，[单文件 COPY](gporca_alignment_a5_family_audit.md#单文件导出)已接关系孩子，[INSERT 与 CTAS](gporca_alignment_a5_family_audit.md#插入与建表写入)已接 DuckDB 单输入写入，[UPDATE、DELETE 与 MERGE](gporca_alignment_a5_family_audit.md#更新删除与合并写入)已验证行标识和动作分派，[哈希表达式键](gporca_alignment_a5_family_audit.md#哈希表达式键)已接安全等值与空值安全等值，[写入返回投影](gporca_alignment_a5_family_audit.md#返回写入结果)已验证四类动作及旧行片段，[扫描空集证明](gporca_alignment_a5_family_audit.md#扫描空集证明)已通过安全视图原文件，[分区与多文件导出](gporca_alignment_a5_family_audit.md#分区与多文件导出)已验证三种 CSV 写入选项，[动作与共享规则边界](gporca_alignment_a5_family_audit.md#动作与共享规则边界)已核对写入隔离和 DDL 分类，[第 46 项任意谓词连接](gporca_alignment_a5_family_audit.md#任意谓词连接的聚合共享)已验证安全聚合输入共享，[第 43 项条件分支与直接输出](gporca_alignment_a5_family_audit.md#条件分支与直接输出共享)已消除直接输出在后的漏匹配，[易变投影内的确定性子树](gporca_alignment_a5_family_audit.md#易变投影内的确定性子树)已通过原始 SQL 门。[第 24 项连接空集上拉](gporca_alignment_a5_family_audit.md#连接空集上拉)已消除普通表另一侧扫描。[第 2、23 项空定义内联](gporca_alignment_a5_family_audit.md#空定义内联)已通过原文件两个计划断言。
[查询生成枚举](gporca_alignment_a5_family_audit.md#查询生成枚举)已验证排序、转换及失败恢复。[数据库导出](gporca_alignment_a5_family_audit.md#数据库导出)已验证单表和多表 CSV 回导及语句预算。
本轮 #6 已消除空 CTE 原例的两次物化读取，查询枚举和导出新增固定入口，尚无全域性能结论。
[单引用内联](gporca_alignment_a5_family_audit.md#单引用内联)已验证扫描、过滤与聚合。[物化 CTE 过滤](gporca_alignment_a5_family_audit.md#物化-cte-过滤)已验证直接读取，跨层依赖与可能抛错谓词仍缺证明。
[第 4 项连接转半连接](gporca_alignment_a5_family_audit.md#连接转半连接)已验证双扫描、重复不敏感聚合与原预算。
[第 3、5 项聚合扫描合并](gporca_alignment_a5_family_audit.md#聚合扫描合并)已验证同布局双扫描和原预算。
多消费者自连接与多分支标量合并待共享请求和列布局补证。
[第 8 项常量传播](gporca_alignment_a5_family_audit.md#跨算子常量传播)已验证独立禁用与零预算。
[第 10 项常量 MARK](gporca_alignment_a5_family_audit.md#单行常量-mark)已消除原例扫描。
[第 12 项过滤 MARK](gporca_alignment_a5_family_audit.md#过滤-mark)已使普通 IN 选中 SEMI，双层与非空证明仍开放。
[第 13 项固定键域](gporca_alignment_a5_family_audit.md#固定键域)已验证插入。
[冗余固定键域](gporca_alignment_a5_family_audit.md#移除冗余固定键域)已验证显式 SEMI。
[运行时键域](gporca_alignment_a5_family_audit.md#运行时键域)已验证单生产者双读取。已有 CTE 的增量读取与 #3、#5 联验。
[第 16 项正则范围](gporca_alignment_a5_family_audit.md#正则范围)已修复易变输入重复求值，FULL JOIN 行组裁剪交第 30 项。
[候选间接环](gporca_alignment_a5_family_audit.md#候选间接环)已阻止可选方案中断规划。[第 17 项 IN 列表](gporca_alignment_a5_family_audit.md#常量-in-列表)已接投影与单扫描候选，复杂放置与选胜仍开放。[第 19 项分组集](gporca_alignment_a5_family_audit.md#分组集候选)已接级联与共享分支。[第 20 项聚合后过滤](gporca_alignment_a5_family_audit.md#聚合后过滤)已覆盖直接分支。[第 21 项递归调度](gporca_alignment_a5_family_audit.md#递归调度域)已消除管线内部错误，[关联域限制](gporca_alignment_a5_family_audit.md#关联域限制)使原例从 3000 行降至 3 行。[第 25 至 27 项](gporca_alignment_a5_family_audit.md#集合运算与窗口自连接)已复核集合运算和窗口共享，MARK 沿用已有规则。[第 28、29 项](gporca_alignment_a5_family_audit.md#投影上拉与窗口连接下推)已暴露连接输入并验证窗口分区依赖。[第 30 项外连接](gporca_alignment_a5_family_audit.md#外连接简化)已恢复正则行组裁剪。[第 31、32 项](gporca_alignment_a5_family_audit.md#冗余去重与连接消除)已接唯一性证明，列裁剪后的连接消除随第 39 至 41 项复核。[第 33 至 37 项](gporca_alignment_a5_family_audit.md#条件聚合与排序键)已复核，聚合复用缺口和部分聚合计划差异仍开放。#11 随项登记。
**2026-12-21 阶段复盘**　实施计划勾选 229 → 237，未勾选 28 → 25，清单变化不能换算成交付比例。
递归调度错误和正则裁剪已有直接收益。第 36、37 项强制 CBO 整份通过 0/8 → 3/8，其余停在计划断言。
逐条接入持续累积共享和选胜问题，尚无整体产品复验。#6 先回核公共表达式与公共子计划，
联验 #3 的原始与共享候选、实际求值和临时列，再用 #5 区分候选缺失与成本误选。
限现有投影、聚合、重复扫描和二次聚合原例各做一次对照，能定位共同缺口就修公共机制，证据不足则留给原产品门。
[同域共享复验](gporca_alignment_a5_6_expression_sharing.md#同域共享复验)已关闭 E2 两项，[重复扫描和二次聚合](gporca_alignment_a5_family_audit.md#双扫描与二次聚合对照)已区分候选缺口与计划差异。[第 38 至 42 项](gporca_alignment_a5_family_audit.md#关联展开与裁列后消除)已消除原例多余连接，[第 43 至 50 项](gporca_alignment_a5_family_audit.md#限制投影与行组裁剪)已补 LIMIT 与行组裁剪，[第 45 项连接方向](gporca_alignment_a5_family_audit.md#比较连接的构建侧)已验证双候选，[第 51 项延迟物化](gporca_alignment_a5_family_audit.md#按行号延迟取列)已验证成对扫描候选，[第 52 至 65 项入口复核](gporca_alignment_a5_family_audit.md#末段入口与读取器下推)已接读取器下推，[第 54、55 项窗口消除与融合](gporca_alignment_a5_family_audit.md#窗口消除与融合)已通过定向回归，[第 53 项投影放置](gporca_alignment_a5_family_audit.md#连接两侧的计算投影)已验证双向候选，[第 59 项过滤重排](gporca_alignment_a5_family_audit.md#过滤条件的初始顺序)已通过原例和相邻验证，[第 61 项运行时连接过滤](gporca_alignment_a5_family_audit.md#运行时连接过滤)已通过原例。按既有矩阵归并剩余缺口，#3 已完成[E1 与 E3 固定候选复验](gporca_alignment_a5_6_expression_sharing.md#求值域及固定候选复验)，[聚合投影按批次计价](gporca_alignment_a5_6_expression_sharing.md#聚合输入的整批计价)已验证。[E5 整数加法交换](gporca_alignment_a5_6_expression_sharing.md#整数列加法的交换匹配)已验证，[谓词公共因子、等值传递和外连接边界](gporca_alignment_a5_6_expression_sharing.md#公共因子和等值传递)已验证，[易变 SEMI 四组对照](gporca_alignment_a5_6_expression_sharing.md#易变谓词的入口对照)已修复结果及序列差异，原文件强制 CBO 通过。[#5 无分组整数累加](gporca_alignment_a5_avg_sum_cost_audit.md#无分组整数累加工作)已修复伴随 COUNT 的中等输入误选，[分组对照](gporca_alignment_a5_avg_sum_cost_audit.md#两组输入的固定计划复核)已结束，两组大输入 SUM 误选交 #9 复核，[E4 原预算共享](gporca_alignment_a6_cte_admission.md#重复分组输入的投影与裁列)已恢复，[预处理已限定到消费路径](gporca_alignment_a6_cte_admission.md#按共享聚合的消费路径保留绑定)，[过滤和投影输入](gporca_alignment_a6_cte_admission.md#聚合下方的过滤与投影)已恢复共享，[独立裁列与共享竞争](gporca_alignment_a6_cte_admission.md#独立裁列与共享聚合竞争)已核对三种输入，[三级转读链](gporca_alignment_a6_cte_admission.md#三级依赖转读的预留与实测峰值)已核对预留及本地峰值，[受限内存溢写与释放](gporca_alignment_a6_cte_admission.md#两级与三级转读的受限内存对照)已验证，已核对[共享存储提前停止边界](gporca_alignment_a6_cte_admission.md#缓冲窗口与共享存储的提前停止边界)，#9 保留双线程峰值及交付定价，受限去重已核对[同基数输入的停止位置](gporca_alignment_a5_limited_distinct.md#同基数输入的停止位置)。

**2026-12-22 收敛复盘**　A5/A6 已勾选 237 → 242，未勾选 25 → 23。最近四次 CTE 验证定位了读取与溢写差异，
没有改变生产实现，暂停扩展转读样本。未取得整体性能相对基线的新结论。已修复 STRUCT 子向量漏计，
已提前开展 #9 产品门盘点，与 #6 剩余覆盖矩阵对照，列出正确性、覆盖、规划耗时、执行退化和资源缺口。
用这些差距安排后续修复，完整复验仍在接口稳定后执行。保留原门槛，不重复短查询归因。

**2026-12-22 阶段边界**　Q04 已恢复 6 MiB 准入，第 34 项物化连接图原例扫描由 7 次降至 4 次，
第 36 项已恢复有上界证明的窄累加器。详见[算子核查](gporca_alignment_a5_family_audit.md#第-34-项多表核心)。
本阶段限第 36、37 项既有失败分类和 #6 矩阵复核。保留原计划断言和未通过记录，分别核对结果、
候选缺失、成本误选与显示差异。分类后转入 #9 同版测量，以实际退化决定修复顺序。
其余缺口继续由原条目跟踪，所有适用矩阵行和产品门仍须验收。当前局部收益无法推断整体性能。

**#9 产品门盘点（2026-12-22）**　按当前工作区复核，已有未提交的矩阵和基线修改，独立提交树需另验。

| 维度 | 可复用证据 | 缺口与处置 |
| --- | --- | --- |
| #6 范围 | physical_plan_generator.cpp 的 68 个分派与矩阵集合一致，RunBuiltInOptimizers 的 65 次调用顺序逐项一致（55 种）。plan_*.cpp 有 55 个，expression_rewriter.cpp 注册 40 条规则，按此取代矩阵旧段的 54/39 计数。 | 名称匹配只证明清单范围。[第 34 项](gporca_alignment_a5_family_audit.md#第-34-项分组状态复用与跨阶段选胜)默认预算已消除第 52 行双扫，[8 条结果通过，6 条计划断言未通过](gporca_alignment_a5_family_audit.md#聚合复用的结果与计划分项复核)。第 209 行已有成本竞争，[物化 CTE 复制](gporca_alignment_a5_family_audit.md#物化-cte-片段的生产者列序)已通过换序与中断验证，复用证明仍开放。 |
| 正确性与稳定性 | [历史默认快测](acceptance/s6_correctness.md) 10440 通过、229 跳过及[分批 CBO](gporca_alignment_a6_source_registry.md)可复用选择方法。 | [TopKey 原例](gporca_alignment_a6_source_registry.md#topkey-中断交付复核)已核对任务间请求交付及恢复，待稳定版本集成复验。旧快测及孤立通过均不能消除失败。接口稳定后复核完整选择、配置、跳过原因和原生形态失败。 |
| 规划与执行 | [S0](baseline/protocol.md) 固定 11 例可核入口，[S6](acceptance/s6_performance.md)保留固定根和留出对照。 | [同版小语料](#同版小语料预警)有 8 例越门，先查 q03、q11 和 q04 的规划工作量。按原协议分开规划与执行、原生与 CBO，[双组 SUM 误选已修正](gporca_alignment_a5_avg_sum_cost_audit.md#按组批量更新的排列成本)，保留 AVG 原计划门，不从单条计划推断整体收益。 |
| 资源 | [受限去重](gporca_alignment_a5_limited_distinct.md#固定分组向量容量)与 [CTE](gporca_alignment_a6_cte_admission.md)已有分量和停止证据。 | 同版核实并发消费、实际峰值、溢写、释放与取消。硬资源风险优先于局部性能校准。 |

所有适用行有迁移及验证证据才关闭，依赖 #3/#5 的行保持开放。排除重复短查询归因、任意组合穷举和调度模拟。

| 顺序 | 优先级 | 工作与退出条件 |
| --- | --- | --- |
| 1 | P0 #9、#10 | [6da107a 冻结版集成](#10-6da107a-冻结版集成)已通过。仅随相关代码变化复核，保留原失败及未测范围。 |
| 2 | P0 #4 | 原分组留出已关闭。其余交付路径保留执行器回退，按矩阵核对。保留阻塞、重扫、取消、峰值和 H=1 与 H>1 差异，单机结果不作分布式验收。 |
| 3 | P1 #6、#3、#5 | 按矩阵补齐共享表达式、公共子计划及物理入口差异，复核聚合定价与固定执行，删除被替代路径。入口检查不替代产品验收。 |
| 4 | A6 #9 | 原产品门复核规划开销、AVG 原断言、宽聚合、并发、偏斜和资源边界。双组 SUM 定价和受限去重并发已有结论，随相关变更或新反例重开。只凭整体重复工作的证据重开规划优化。 |
| 5 | #10、#11 | 核对最终提交树与已验版本差异、矩阵、旧代码退出、来源许可、依赖、目标平台及远端一致性。 |

**探索与投入产出**　高潜力性能优化、稳定性改进和功能缺陷允许有限探索。阻塞目标、本轮引入的问题或严重正确性、
可靠性、安全风险优先处理。其他方向在切换前记录主线结论和恢复点，比较预期价值与主线延期成本，一次只验证一个假设。

- 启动前说明线索、受影响查询或用户、可能收益和最小验证方法。性能看频率、绝对耗时与可削减工作量，
  稳定性和功能看触发概率、影响范围与后果。估入开发、回归、资源和长期维护成本，明确本轮工时或实验次数上限及退出条件。
- 可先用一次低成本对照、复现或画像估计收益。只有新证据表明继续投入值得，才明确下一轮预算和预期产出。
  到达上限即停下复核，收益有限、成本超预期或无新证据则记录结论和恢复条件，返回主线。禁止无上限试验或换变体反复重试。
- 连续多轮无实质进展必须暂停该方向并重评路线。范围内未决缺陷保持开放，其余候选不自动排期。
  每阶段结束或连续多轮优化后复核基线、端到端指标和剩余差距。总体达标即结束，不另加门槛。

2026-12-22，#6 历史规则 38/41 已[核对入口和候选范围](gporca_alignment_a5_family_audit.md#共享规则入口与候选范围)。
重复排名窗口和大规模过滤内连接可与独立路径竞争。[多表对照](gporca_alignment_a5_family_audit.md#重复过滤连接与多表出现位置)
显示 800 万行客户端中位数 131.46 → 117.22 ms，小输入保留独立连接。结束本轮共享形态扩展。
[#6 分派归属与阻断项](gporca_alignment_a5_family_audit.md#当前分派归属与阻断项)已复核管理动作输入和重复规则入口，修复统计裁列。其余行保持开放。#9 保留产品级规划差距。
没有新证据不继续寻找 EXPLAIN 差异或细调搜索门槛。

### 各工作包的证据与未决项

以下按稳定编号引用。历史记录中的探索建议不自动启动工作，执行顺序以上表为准。

| 编号 | 优先级 | 归属与旧序 | 剩余事项与关闭条件 |
| --- | --- | --- | --- |
| 1 | P0 | A5 Task 8.1，旧 2 | **探索生命周期与晚到绑定闭包**。分派缓存已[按表达式校验共享资格](gporca_alignment_a6_cte_admission.md#按表达式校验共享资格)。[递归绑定共享模式](gporca_alignment_a6_q16_physical_work_attribution.md#递归绑定共享模式)和[归并后复用未变化的绑定历史](gporca_alignment_a6_q16_physical_work_attribution.md#归并后复用未变化的绑定历史)已接入。[调度前检查不可变根属性](gporca_alignment_a6_q16_physical_work_attribution.md#调度前检查不可变根属性)已验证。[匹配时记录组签名](gporca_alignment_a6_q16_physical_work_attribution.md#匹配时记录组签名)复用完整组依赖。[已调度的根表达式直接进入匹配](gporca_alignment_a6_q16_physical_work_attribution.md#已调度的根表达式直接进入匹配)。[同组动态 Promise 与分段恢复的 72 种串行对照](gporca_alignment_a6_late_binding_barrier_resume.md#动态-promise-和分段恢复的串行对照)通过。[跨组归并与阶段规则切换](gporca_alignment_a6_late_binding_barrier_resume.md#跨组归并与阶段规则切换)已覆盖完整阶段，[归并阶段的全部工作量停止点](gporca_alignment_a6_late_binding_barrier_resume.md#归并阶段的全部工作量停止点)已与串行闭包对照。[Join 候选发布后中断换阶段](gporca_alignment_a6_late_binding_barrier_resume.md#已发布-join-候选后停止并切换阶段)已验证。[发布后真实超时与八种连接树覆盖](gporca_alignment_a6_late_binding_barrier_resume.md#join-发布后超时与连接树覆盖)已验证。[换序归并后的不透明输入与展开绑定](gporca_alignment_a6_late_binding_barrier_resume.md#换序归并后的不透明输入与展开绑定)已覆盖两个归并方向、逐个局部工作量停止点、候选换序发布及跨阶段去重。[已有前序方案时的 Join 中断恢复](gporca_alignment_a6_late_binding_barrier_resume.md#已有前序方案时的-join-中断恢复)和[三角连接及连续超时恢复](gporca_alignment_a6_late_binding_barrier_resume.md#三角连接及连续超时恢复)已验证。[Promise 中断后漏掉晚到候选](gporca_alignment_a6_late_binding_barrier_resume.md#promise-中断时保留晚到规则和绑定游标)已修复。[候选发布记录扩容](gporca_alignment_a6_late_binding_barrier_resume.md#候选发布记录的扩容成本)已消除逐条搬移全部历史的开销。[Promise 与绑定回调](gporca_alignment_a6_late_binding_barrier_resume.md#promise-与绑定回调的只读检查)已共用 Memo 只读检查。[宽输入在短阶段中恢复复核](gporca_alignment_a6_late_binding_barrier_resume.md#宽输入在短阶段中恢复复核)已修复排队变换和晚到绑定重复检查同一前缀造成的停滞。[物理实现任务的预算恢复](gporca_alignment_a6_late_binding_barrier_resume.md#物理实现任务的预算恢复)已覆盖模板前缀、宽输入和多成员组。[物理模板工厂跨阶段续跑](gporca_alignment_a6_late_binding_barrier_resume.md#物理模板工厂跨阶段续跑)已覆盖原生过滤与聚合。[同一阶段重试保留根任务](gporca_alignment_a6_late_binding_barrier_resume.md#同一阶段重试保留根任务)已延伸到[定价及子任务恢复](gporca_alignment_a6_late_binding_barrier_resume.md#定价及子任务恢复)。[深层比较与依赖环检查](gporca_alignment_a6_late_binding_barrier_resume.md#深层比较与依赖环检查)可在短阶段恢复。[按来源读取实现和晚到补偿](gporca_alignment_a6_late_binding_barrier_resume.md#按来源读取实现和晚到补偿)已覆盖混合优先级。[来源索引的分配与遍历](gporca_alignment_a6_late_binding_barrier_resume.md#来源索引的分配与遍历)已完成对照。[派发后的规则复核](gporca_alignment_a6_late_binding_barrier_resume.md#派发后的规则复核在短阶段恢复)已保留跨段进度。[宽组连续变更](gporca_alignment_a6_late_binding_barrier_resume.md#宽组晚到绑定期间连续变更)已逐对验证晚到绑定。[部分发布后修订变化](gporca_alignment_a6_late_binding_barrier_resume.md#部分发布后修订变化)已覆盖目标组归并、重试与 Promise 撤回。[多节点候选的生成计费](gporca_alignment_a6_late_binding_barrier_resume.md#多节点候选的生成计费跨阶段恢复)已支持分段恢复。[原生 CSE 生成](gporca_alignment_a6_late_binding_barrier_resume.md#原生-cse-在选定共享位置后恢复生成)已能在选定共享位置后恢复。[宽输入列校验和索引](gporca_alignment_a6_late_binding_barrier_resume.md#宽输入列校验和索引的分段恢复)已验证 257 列分段恢复。[共享位置选择中断](gporca_alignment_a6_late_binding_barrier_resume.md#同序宽输出与共享位置选择中断)已保留完整分析。[宽投影从分析到发布](gporca_alignment_a6_late_binding_barrier_resume.md#宽投影从分析到发布的分段恢复)已覆盖首尾共享和中间透传。[密集投影的计数与位置选择](gporca_alignment_a6_late_binding_barrier_resume.md#密集投影的计数与位置选择)已覆盖 128 列嵌套表达式。[长碰撞链](gporca_alignment_a6_late_binding_barrier_resume.md#密集投影的长碰撞链)已覆盖同哈希逆序匹配。[宽聚合与重复 FILTER](gporca_alignment_a6_late_binding_barrier_resume.md#宽聚合与重复-filter-的分段恢复)已覆盖分组与无分组。[多分组键与聚合内排序](gporca_alignment_a6_late_binding_barrier_resume.md#多分组键与聚合内排序)已覆盖 65 个分组键及空分组集。[深层标量的判等计费](gporca_alignment_a6_late_binding_barrier_resume.md#深层标量的判等计费)已覆盖两棵树合计超过一段。[单棵标量树超过阶段预算](gporca_alignment_a6_late_binding_barrier_resume.md#单棵标量树超过阶段预算)已覆盖 96 层和 128 个参数。[标量分析的分配峰值与阶段超时](gporca_alignment_a6_late_binding_barrier_resume.md#标量分析的分配峰值与阶段超时)已完成首轮对照。[深层路径存储](gporca_alignment_a6_late_binding_barrier_resume.md#嵌套标量的路径索引)已改为按节点保存父索引。[宽参数临时峰值](gporca_alignment_a6_late_binding_barrier_resume.md#标量遍历计数与路径缓冲复用)已通过两种预算下的资源对照。[候选重写与登记](gporca_alignment_a6_late_binding_barrier_resume.md#候选重写与登记)已验证暂停状态释放。[聚合统计回调](gporca_alignment_a5_count_statistics_bounds.md#跨阶段恢复聚合统计)已支持列和聚合调用间恢复。[单个聚合过滤表达式](gporca_alignment_a5_count_statistics_bounds.md#单个聚合调用内的递归恢复)已按子表达式恢复，[COALESCE 清理](gporca_alignment_a5_count_statistics_bounds.md#coalesce-参数清理)改为线性搬移。[聚合统计的单输入片段复制](gporca_alignment_a5_count_statistics_bounds.md#单输入片段复制和形状检查)已支持阶段恢复。[物化 CTE 列证明恢复](gporca_alignment_a5_count_statistics_bounds.md#物化-cte-列证明恢复)已覆盖聚合统计的直接别名。[聚合函数重写恢复](gporca_alignment_a5_count_statistics_bounds.md#聚合函数重写恢复)已覆盖单输入链和多层投影。[公共聚合跨阶段恢复](gporca_alignment_a5_common_aggregate.md#公共聚合跨阶段恢复)已覆盖宽投影和嵌套列引用。[聚合输出裁剪跨阶段恢复](gporca_alignment_a5_aggregate_projection_slots.md#聚合输出裁剪跨阶段恢复)已覆盖 HAVING 和嵌套引用。[DISTINCT 多分支跨阶段恢复](gporca_alignment_a5_aggregate_alternatives.md#distinct-多分支跨阶段恢复)已覆盖共享 CTE 和 NULL 分组。[压缩候选的分组集检查](gporca_alignment_a6_late_binding_barrier_resume.md#压缩候选的分组集检查)已按访问计费并在首次缺键时停止。[压缩候选的跨阶段恢复](gporca_alignment_a6_late_binding_barrier_resume.md#压缩候选的跨阶段恢复)覆盖排序、分组聚合和双输入比较连接。[压缩器的宽列遍历与中断](gporca_alignment_a6_late_binding_barrier_resume.md#压缩器的宽列遍历与中断)已消除三处嵌套查找。[压缩投影的逐列恢复](gporca_alignment_a6_late_binding_barrier_resume.md#压缩投影的逐列恢复)已覆盖绑定映射和输入输出表达式。[双输入晚到绑定的闭包对照](gporca_alignment_a6_late_binding_barrier_resume.md#双输入晚到绑定的闭包对照)已验证 72 种组合。[宽列换序成员的绑定键恢复](gporca_alignment_a6_late_binding_barrier_resume.md#宽列换序成员的绑定键恢复)已覆盖布局和统计依赖。[重复表达式链的分段解析](gporca_alignment_a6_late_binding_barrier_resume.md#重复表达式链的分段解析)覆盖暂停后再次归并。[归并重建表达式索引](gporca_alignment_a6_late_binding_barrier_resume.md#归并重建表达式索引)已移除逐成员扫描和索引备份。[归并期间响应查询中断](gporca_alignment_a6_late_binding_barrier_resume.md#归并期间响应查询中断)覆盖大组遍历、重建和索引发布前的取消。[归并按需保存回滚状态](gporca_alignment_a6_late_binding_barrier_resume.md#归并按需保存回滚状态)已去掉全 Memo 备份。[按父依赖更新表达式索引](gporca_alignment_a6_late_binding_barrier_resume.md#按父依赖更新表达式索引)已跳过无关组的哈希重算。[多对父组的同余归并](gporca_alignment_a6_late_binding_barrier_resume.md#多对父组的同余归并)在已处理的键仍有效时继续遍历。[多层父组按需哈希](gporca_alignment_a6_late_binding_barrier_resume.md#多层父组按需哈希)已取消稀疏路径的上层键预计算。[Join 枚举复用扫描组](gporca_alignment_a6_late_binding_barrier_resume.md#join-枚举复用扫描组)已移除每个候选的完整片段复制。[有上限规则的候选发布](gporca_alignment_a6_late_binding_barrier_resume.md#有上限规则的候选发布)已支持跨外层暂停恢复。[Join 生成分段恢复](gporca_alignment_a6_late_binding_barrier_resume.md#join-生成分段恢复)已覆盖划分到候选暂存。[Join 准备分段恢复](gporca_alignment_a6_late_binding_barrier_resume.md#join-准备分段恢复)已覆盖嵌套片段复制、布局和谓词排序。[Join 枚举只读取绑定](gporca_alignment_a6_late_binding_barrier_resume.md#join-枚举只读取绑定)已移除枚举建图期间的扫描基数回调。[Join 建图分段恢复](gporca_alignment_a6_late_binding_barrier_resume.md#join-建图分段恢复)已覆盖绑定校验、端点、谓词登记和普通建边。[Join 区域遍历恢复](gporca_alignment_a6_late_binding_barrier_resume.md#join-区域遍历恢复)已覆盖逐节点提取和逐关系登记，枚举跳过估算专用的等价闭包。[Join 宽表绑定恢复](gporca_alignment_a6_late_binding_barrier_resume.md#join-宽表绑定恢复)已覆盖分批归一化及布局移交。[Join 条件与冲突分析恢复](gporca_alignment_a6_late_binding_barrier_resume.md#join-条件与冲突分析恢复)已覆盖逐条件提取和逐算子冲突处理。[Join 算子树恢复](gporca_alignment_a6_late_binding_barrier_resume.md#join-算子树恢复)已覆盖节点访问、条件绑定及父节点登记。[Join 后代区间与谓词归属](gporca_alignment_a6_late_binding_barrier_resume.md#join-后代区间与谓词归属)已移除纯 INNER 冲突扫描，分批处理谓词归属。[TopN 和单侧聚合片段恢复](gporca_alignment_a6_late_binding_barrier_resume.md#topn-和单侧聚合片段恢复)已覆盖复制、捕获和暂存。[集合操作片段恢复](gporca_alignment_a6_late_binding_barrier_resume.md#集合操作片段恢复)已覆盖两个不透明输入的 EXCEPT ALL 和 INTERSECT ALL 聚合候选。[TopKey 片段恢复](gporca_alignment_a6_late_binding_barrier_resume.md#topkey-片段恢复)已覆盖普通键、派生键与无序分组 LIMIT。[直接扫描下推恢复](gporca_alignment_a6_late_binding_barrier_resume.md#直接扫描下推恢复)已覆盖 FILTER 到 GET 的全部及部分下推。[宽谓词安全检查](gporca_alignment_a6_late_binding_barrier_resume.md#宽谓词安全检查)已支持逐表达式根恢复。[过滤区域安全属性恢复](gporca_alignment_a6_late_binding_barrier_resume.md#过滤区域安全属性恢复)已覆盖跨组遍历。[宽输入属性读取](gporca_alignment_a6_late_binding_barrier_resume.md#宽输入属性读取)已覆盖布局校验与末列映射。[谓词蕴含恢复](gporca_alignment_a6_late_binding_barrier_resume.md#谓词蕴含恢复)已覆盖多层投影及等价成员。[约束收集与去重恢复](gporca_alignment_a6_late_binding_barrier_resume.md#约束收集与去重恢复)已覆盖多层输入、重复约束及缓存读取。[列生命周期布局恢复](gporca_alignment_a6_late_binding_barrier_resume.md#列生命周期布局恢复)已覆盖常规投影、聚合及连接候选。[调试投影恢复](gporca_alignment_a6_late_binding_barrier_resume.md#调试投影恢复)已覆盖合成投影及笛卡尔积。[多输入过滤片段恢复](gporca_alignment_a6_late_binding_barrier_resume.md#多输入过滤片段恢复)已覆盖集合布局和扫描复用。[关系过滤规则恢复](gporca_alignment_a6_late_binding_barrier_resume.md#关系过滤规则恢复)已接入合法性、属性准备和候选生成。[回调完成与父任务唤醒时的截止检查](gporca_alignment_a6_late_binding_barrier_resume.md#回调完成与父任务唤醒时的截止检查)已覆盖末次回调。[宽依赖图的逐边恢复](gporca_alignment_a6_late_binding_barrier_resume.md#宽依赖图的逐边恢复)已覆盖共享叶子和末分支回环。[分段派发表达式任务](gporca_alignment_a6_late_binding_barrier_resume.md#分段派发表达式任务)已覆盖排序与逐子任务挂接。[物理候选的标量与子统计恢复](gporca_alignment_a6_late_binding_barrier_resume.md#物理候选的标量与子统计恢复)已覆盖宽谓词和集合映射。[宽物理请求与候选布局恢复](gporca_alignment_a6_late_binding_barrier_resume.md#宽物理请求与候选布局恢复)已覆盖扫描、投影和 UNION ALL。[排序补偿的分段恢复](gporca_alignment_a6_late_binding_barrier_resume.md#排序补偿的分段恢复)已覆盖发现及模板准备。[别名子请求恢复](gporca_alignment_a6_late_binding_barrier_resume.md#别名子请求恢复)覆盖子组置换。[统计列反向映射](gporca_alignment_a6_late_binding_barrier_resume.md#统计列反向映射)覆盖父组置换。[普通排序与 TopN](gporca_alignment_a6_late_binding_barrier_resume.md#普通排序与-topn)已覆盖宽键和输出裁剪。[分区排序来源](gporca_alignment_a6_late_binding_barrier_resume.md#分区排序来源)已覆盖分支合并后的顺序恢复。[规则适用性和绑定回调的期限检查](gporca_alignment_a6_late_binding_barrier_resume.md#规则适用性和绑定回调的期限检查)已覆盖回调边界。[候选发布前的额度和映射检查](gporca_alignment_a6_late_binding_barrier_resume.md#候选发布前的额度和映射检查)覆盖直接提交和规则作业。[绑定历史的分批发布](gporca_alignment_a6_late_binding_barrier_resume.md#绑定历史的分批发布)已覆盖无候选的受限规则。[历史归一化与增量哈希](gporca_alignment_a6_late_binding_barrier_resume.md#历史归一化与增量哈希)已覆盖发布间隙的归一化。[聚合形状校验与生成恢复计费](gporca_alignment_a6_late_binding_barrier_resume.md#聚合形状校验与生成恢复计费)已对照分段与串行 GENERATE 用量。[三单位阶段的规则访问与聚合合法性恢复](gporca_alignment_a6_late_binding_barrier_resume.md#三单位阶段的规则访问与聚合合法性恢复)已覆盖公共聚合与列裁剪。[两单位阶段的排队变换输入复查](gporca_alignment_a6_late_binding_barrier_resume.md#两单位阶段的排队变换输入复查)覆盖 64 路输入和中途修订。[探索输入与依赖登记](gporca_alignment_a6_late_binding_barrier_resume.md#两单位阶段的探索输入与依赖登记)已覆盖两单位阶段的公共聚合与未用聚合裁剪。[物理实现依赖登记](gporca_alignment_a6_late_binding_barrier_resume.md#两单位阶段的物理实现依赖登记)已覆盖两单位阶段的宽输入和宽组。[子请求与排序补偿](gporca_alignment_a6_late_binding_barrier_resume.md#两单位阶段的子请求与排序补偿)已对照两单位阶段与连续成本搜索。[可选种子计划](gporca_alignment_a6_late_binding_barrier_resume.md#可选种子计划的深层子请求恢复)已消除深层分段恢复时的重复子请求。[单单位原生候选准备](gporca_alignment_a6_late_binding_barrier_resume.md#单单位原生候选准备)已覆盖宽布局、过滤、排序和多路 UNION ALL。[字符串投影准备](gporca_alignment_a6_late_binding_barrier_resume.md#字符串投影的扫描与物化估算恢复)已核对分段扫描和物化估算。[选定成本恢复](gporca_alignment_a6_late_binding_barrier_resume.md#字符串投影的选定成本恢复)已核对两单位阶段下的完整字符串投影搜索。[排序强制算子](gporca_alignment_a6_late_binding_barrier_resume.md#排序强制算子的选定成本恢复)已核对宽键完整搜索与行数变化时的重新登记。[物化 CTE 生产端](gporca_alignment_a6_late_binding_barrier_resume.md#物化-cte-的生产端存储估算恢复)已核对宽布局和跨块字符串堆恢复。[CTE 消费端](gporca_alignment_a6_late_binding_barrier_resume.md#cte-消费端的有序属性恢复)已核对跨组排序键映射和生产计划切换。[生产端重排与投影布局](gporca_alignment_a6_late_binding_barrier_resume.md#cte-生产端重排请求与选定投影布局恢复)已核对安全拒绝、列序交换和作业数。[TopKey 来源容量](gporca_alignment_a6_late_binding_barrier_resume.md#topkey-键类型与选定来源容量恢复)已核对嵌套类型、单来源和双来源分段搜索。[Window 候选准备](gporca_alignment_a6_late_binding_barrier_resume.md#window-候选的列布局与统计请求恢复)已核对宽列、交换列序和统计请求。[函数统计传播](gporca_alignment_a6_late_binding_barrier_resume.md#函数统计传播与窗口元数据恢复)已核对局部聚合与窗口传播、选定窗口输入的回调次数。[Window 唯一键推导](gporca_alignment_a6_late_binding_barrier_resume.md#window-唯一键推导恢复)和[分区检查](gporca_alignment_a6_late_binding_barrier_resume.md#window-分区检查恢复)已通过单单位恢复对照。[Window 属性与定价](gporca_alignment_a6_late_binding_barrier_resume.md#window-属性传播与定价恢复)已验证固定输入下的全程终结。[Window 查询中断](gporca_alignment_a6_late_binding_barrier_resume.md#window-规划中断与查询超时)已核对分区回调边界。[Window 分组阶段时限](gporca_alignment_a6_late_binding_barrier_resume.md#window-分组的阶段时限)已核对重复暂停和恢复。继续验证长回调内的超时响应、其余生成回调内部循环、Group/Expression Job、归并及规则历史。[单单位调度与晚到投影定价](gporca_alignment_a6_late_binding_barrier_resume.md#单单位阶段的调度与晚到投影定价)已覆盖两种根方案。[Join 合法性与多候选发布](gporca_alignment_a6_late_binding_barrier_resume.md#join-合法性与多候选发布的单单位恢复)已核对固定规则额度下的四表链。[跨组归并后的物理竞争](gporca_alignment_a6_late_binding_barrier_resume.md#跨组归并后的物理竞争)已核对三组投影的成本和列序。[RowNumber 扫描生成](gporca_alignment_a6_late_binding_barrier_resume.md#rownumber-扫描生成的单单位恢复)已核对单单位恢复和投影索引分配。[共享聚合的单单位恢复](gporca_alignment_a6_late_binding_barrier_resume.md#共享聚合的单单位恢复)已覆盖两种生产者布局。[分区规则合法性与输入链恢复](gporca_alignment_a6_late_binding_barrier_resume.md#分区规则合法性与输入链恢复)已覆盖小表拒绝及大表输入链。[分区候选构造](gporca_alignment_a6_late_binding_barrier_resume.md#分区候选构造的单单位恢复)已覆盖大表排序分支。[分区范围计算](gporca_alignment_a6_late_binding_barrier_resume.md#分区范围计算的单单位恢复)已验证全程单单位和多列选键。[固定总预算下的探索依赖登记](gporca_alignment_a6_late_binding_barrier_resume.md#固定总预算下的探索依赖登记)已核对分区发布临界点。[按有序段归并分区统计](gporca_alignment_a6_late_binding_barrier_resume.md#按有序段归并分区统计)已恢复三条查询的原预算覆盖。[固定总预算下的实现依赖登记](gporca_alignment_a6_late_binding_barrier_resume.md#固定总预算下的实现依赖登记)已核对多成员和多输入任务顺序。[实现任务跨 Memo 修订恢复](gporca_alignment_a6_late_binding_barrier_resume.md#实现任务跨-memo-修订恢复)已核对六处暂停及三类修订。[共享分支匹配](gporca_alignment_a6_late_binding_barrier_resume.md#共享分支匹配的查询中断)已验证取消及超时后的计划完整性。[匹配阶段恢复](gporca_alignment_a6_late_binding_barrier_resume.md#共享分支匹配的阶段恢复)已覆盖签名遍历和输出列匹配。[表达式登记](gporca_alignment_a6_late_binding_barrier_resume.md#共享分支的表达式登记恢复)已覆盖重复列换序和逐候选恢复。[共享分支的哈希索引](gporca_alignment_a6_late_binding_barrier_resume.md#共享分支的哈希索引)已验证逆序宽投影和哈希碰撞。[连续修订](gporca_alignment_a6_late_binding_barrier_resume.md#宽组晚到绑定期间连续变更)覆盖父子组依次扩展及部分发布时输入组归并。[双绑定发布](gporca_alignment_a6_late_binding_barrier_resume.md#部分发布后两个绑定的候选竞争)覆盖独立计划、重复计划和动态撤回。[双输入逐次归并](gporca_alignment_a6_late_binding_barrier_resume.md#双输入晚到绑定的闭包对照)已完成 768 组合的串行和穷举对照。[双输入物理竞争](gporca_alignment_a6_late_binding_barrier_resume.md#双输入候选进入物理竞争)验证逐轮根候选定价及剪枝胜者。[四种连接图的闭包与定价](gporca_alignment_a6_late_binding_barrier_resume.md#四种连接图的闭包与定价)已对照有向划分、成本记录与固定根执行。[退役父节点的未展开输入](gporca_alignment_a6_binding_history.md#退役父节点的未展开输入)已按原始绑定、类型和槽位复用同阶段历史。[未命中统计边界的绑定历史](gporca_alignment_a6_binding_history.md#未命中统计边界的绑定历史)沿用相同校验，保留实际读取的统计和过滤依赖。[连续退役后恢复原输入](gporca_alignment_a6_binding_history.md#连续退役后恢复原输入)按整条历史核对。[双输入交错归并](gporca_alignment_a6_binding_history.md#双输入交错归并与统计证明)按输入边区分统计读取。[动态过滤输入](gporca_alignment_a6_binding_history.md#动态过滤输入与隐式统计来源)已覆盖 CTE 生产者归并后的候选发布。[Q16 产品候选图与成本重算](gporca_alignment_a6_q16_physical_work_attribution.md#q16-产品候选图与成本重算)已核对 1274 条记录。[固定子成本与剪枝下界的分段恢复](gporca_alignment_a6_q16_physical_work_attribution.md#固定子成本与剪枝下界的分段恢复)已核对 24 路输入的预算、定价和胜者。[成本计算中的中断与发布](gporca_alignment_a6_q16_physical_work_attribution.md#成本计算中的中断与发布)已核对阶段超时、取消和同阶段重试。[可选子计划的初始定价](gporca_alignment_a6_q16_physical_work_attribution.md#可选子计划的初始定价)已核对超时不发布及恢复复用。[成员游标与生命周期复核](gporca_alignment_a6_group_exploration_completion.md#验证结果与生命周期复核)已验证初始调度和晚到收尾，原预算内完成。[实现与优化任务的物理成员遍历](gporca_alignment_a6_group_exploration_completion.md#实现与优化任务的物理成员遍历)已核对无子节点和失效模板的分段计费。[连接上方的聚合与排序闭包](gporca_alignment_a6_late_binding_barrier_resume.md#连接上方的聚合与排序闭包)已核对三表链、HAVING、完整排序与 TopN。[聚合上方的双向窗口与排序](gporca_alignment_a6_late_binding_barrier_resume.md#聚合上方的双向窗口与排序)已验证窗口逐阶段成本及分段恢复。[连接聚合的双分支共享](gporca_alignment_a6_late_binding_barrier_resume.md#连接聚合的双分支共享)已核对生产者绑定、两种交付策略和固定执行。[双向窗口生产者与保留重复行的集合运算](gporca_alignment_a6_late_binding_barrier_resume.md#双向窗口生产者与保留重复行的集合运算)已验证两种交付和重复行数。[TopN 投影链的合法性恢复](gporca_alignment_a6_late_binding_barrier_resume.md#topn-投影链的合法性恢复)已覆盖单单位恢复与危险投影拒绝。[压缩物化规则的合法性恢复](gporca_alignment_a6_late_binding_barrier_resume.md#压缩物化规则的合法性恢复)已核对排序、分组集和双输入连接。[公共表达式分析与共享位置的单步恢复](gporca_alignment_a5_6_expression_sharing.md#公共表达式分析与共享位置的单步恢复)已核对投影和聚合。[聚合列统计证明的单步恢复](gporca_alignment_a6_late_binding_barrier_resume.md#聚合列统计证明的单步恢复)已覆盖宽 CTE、AVG、DISTINCT 和过滤聚合。[宽 AVG 交错发布后的物理成本图](gporca_alignment_a6_late_binding_barrier_resume.md#宽-avg-交错发布后的物理成本图)已核对完整成本图和固定根。[按发布顺序独立检查剪枝依据](gporca_alignment_a6_late_binding_barrier_resume.md#按发布顺序独立检查剪枝依据)已覆盖手工枚举和连接搜索，并接入公共成本图。跨算子覆盖与独立剪枝证明随第 8 项核对。 |
| 2 | P0 | A5 Task 8.2，旧 3 | **统一 Memo 性质和布局读取**。[合并过滤区域遍历](gporca_alignment_a6_q16_physical_work_attribution.md#合并过滤区域遍历)已验证。[同序统计重映射已复用列数组](gporca_alignment_a5_6_cse_planning_work.md#统计视图复用紧凑列映射)，[固定子计划的部分定价只复制关系统计](gporca_alignment_a6_q16_physical_work_attribution.md#固定子计划定价的关系统计读取)。[快照复用局部改写检查](gporca_alignment_a6_q16_physical_work_attribution.md#快照复用局部改写检查)覆盖过滤、列裁剪、压缩和分区。[SAMPLE 与 LIMITED DISTINCT 已减少统计复制](gporca_alignment_a6_q16_physical_work_attribution.md#sample-与-limited-distinct-的选中统计)，[物理候选派生复用冻结列](gporca_alignment_a6_q16_physical_work_attribution.md#物理候选派生复用冻结列)。[相关查询按引用列读取外层快照](gporca_alignment_a5_4_outer_statistics.md#按引用列读取外层快照)已验证。[代表扫描复用组统计快照](gporca_alignment_a5_6_cse_planning_work.md#代表扫描的统计快照复用)已验证。[子请求使用原始坐标](gporca_alignment_a5_6_cse_planning_work.md#子请求坐标与投影定价)修复混合类型重排丢失种子。[归并后按所需列集合复用上下文](gporca_alignment_a6_native_request_output_slots.md#归并后按所需列集合复用上下文)已验证。[同源统计的校验和规范化](gporca_alignment_a5_6_cse_planning_work.md#同源统计的校验和规范化)已验证。[代表孩子的只读估计](gporca_alignment_a5_6_cse_planning_work.md#代表孩子的只读估计)已覆盖宽输入，[代表输入复用组列快照](gporca_alignment_a5_6_cse_planning_work.md#代表输入复用组列快照)已覆盖首末分组键。[按属性传递方向构建槽位映射](gporca_alignment_a5_6_cse_planning_work.md#按属性传递方向构建槽位映射)已覆盖重复列与父子组换序。[组快照复用缓存的列元数据](gporca_alignment_a5_6_cse_planning_work.md#组快照复用缓存的列元数据)已省去一次深拷贝。[代表投影的输入版本校验](gporca_alignment_a5_6_cse_planning_work.md#代表投影的输入版本校验)已覆盖同组新增候选和输入变化。[过滤区域复用冻结的表达式列表](gporca_alignment_a5_6_cse_planning_work.md#过滤区域复用冻结的表达式列表)已验证重绑与未重绑两条路径。[代表过滤的基线统计](gporca_alignment_a5_6_cse_planning_work.md#代表过滤的基线统计)已验证同一输入与独立输入。[改写扫描的列快照](gporca_alignment_a5_6_cse_planning_work.md#改写扫描的列快照)已去掉发布前的重复深拷贝。[过滤输入能力检查](gporca_alignment_a5_6_cse_planning_work.md#过滤输入能力检查)已在初始计划、模板与候选间复用。[同序宽输出](gporca_alignment_a6_late_binding_barrier_resume.md#同序宽输出与共享位置选择中断)已直接读取冻结绑定。[成员换序输出](gporca_alignment_a6_late_binding_barrier_resume.md#换序输出的分段恢复)已覆盖双向和连续归并。[换序孩子的类型校验](gporca_alignment_a6_late_binding_barrier_resume.md#换序孩子的类型校验)已覆盖修订后排序规则变化。[归并后的输出绑定缓存](gporca_alignment_a6_late_binding_barrier_resume.md#归并后的输出绑定缓存)已消除内部只读绑定副本。[关联列作用域与嵌套排序规则](gporca_alignment_a6_late_binding_barrier_resume.md#关联列作用域与嵌套排序规则)已统一登记、归并和性质读取。[CTE 消费端统计重绑定](gporca_alignment_a5_6_cse_planning_work.md#cte-消费端统计重绑定)已移除临时算子及二次关系统计复制。[宽列统计继承](gporca_alignment_a5_6_cse_planning_work.md#宽列统计继承)已复用聚合证明的列索引。[过滤属性输出槽索引](gporca_alignment_a6_late_binding_barrier_resume.md#过滤属性输出槽索引)已复用子输入的增量查找。[关闭上拉后的约束读取](gporca_alignment_a6_late_binding_barrier_resume.md#关闭上拉后的约束读取)已覆盖过滤和投影链。[完美哈希分组键](gporca_alignment_a5_6_cse_planning_work.md#完美哈希分组键的局部读取和范围移交)已复用输入依赖并移交私有范围。[分组元数据](gporca_alignment_a5_6_cse_planning_work.md#分组元数据的输入列与相关引用)已按分组表达式复制统计并延后相关引用的表号检查。[选中聚合输入](gporca_alignment_a5_6_cse_planning_work.md#选中聚合输入的快照复用)已按子组快照身份复用。[代表输入](gporca_alignment_a5_6_cse_planning_work.md#代表输入直接重绑到父算子)已合并统计重排和父算子重绑。[有序输入的统计快照复用](gporca_alignment_a5_6_cse_planning_work.md#有序输入的统计快照复用)已覆盖排序、窗口和带偏移的 LIMIT。[选中输入直接按目标列复制](gporca_alignment_a5_6_cse_planning_work.md#选中输入直接按目标列复制)已合并快照隔离和列重排。[共享分支的输出绑定](gporca_alignment_a6_late_binding_barrier_resume.md#共享分支的输出绑定)已合并重复读取并支持逐列恢复。[共享聚合的生产者坐标](gporca_alignment_a6_late_binding_barrier_resume.md#共享聚合的生产者坐标)已在匹配时按 Memo 原始布局逐列复核。[分区与压缩规则](gporca_alignment_a5_6_cse_planning_work.md#分区与压缩规则的统计读取)已避免为行数和排序前缀复制整组缓存统计。[只读统计列](gporca_alignment_a5_6_cse_planning_work.md#共享只读统计列与压缩恢复)已供压缩输入、排序前缀和物理候选共用。[代表输入的关系域](gporca_alignment_a5_6_cse_planning_work.md#代表输入的关系统计副本)已按原始绑定单独复制。[列生命周期的别名槽位合成](gporca_alignment_a6_late_binding_barrier_resume.md#列生命周期的别名槽位合成)已覆盖双向归并和单单位恢复。继续核对属性来源、别名坐标、列生命周期、求值及恢复合同。[无分组聚合候选的阶段恢复](gporca_alignment_a6_cte_admission.md#无分组聚合候选的阶段恢复)已通过双分支完整搜索对照。[DISTINCT 与分组聚合的阶段恢复](gporca_alignment_a6_cte_admission.md#distinct-与分组聚合的阶段恢复)已覆盖五种查询。[嵌套键宽度与多线程行组统计](gporca_alignment_a6_cte_admission.md#嵌套键宽度与多线程行组统计)已通过小预算对照，[事务内行组与聚合状态回调](gporca_alignment_a6_cte_admission.md#事务内行组与聚合状态回调)已核对单单位恢复、中断释放及重试。[统计依赖的别名映射和输入登记](gporca_alignment_a6_statistics_dependency_handles.md#统计依赖的别名映射和输入登记)已核对单单位恢复和串行工作量。[规则检查点与统计服务共用槽位预算](gporca_alignment_a6_statistics_dependency_handles.md#规则检查点与统计服务共用槽位预算)，已验证原序、反序及重复读取。[过滤性质按成员和槽位恢复](gporca_alignment_a6_memo_property_handle.md#过滤性质按成员和槽位恢复)，已验证提前命中与完整遍历。[物理候选的按需成员读取](gporca_alignment_a6_memo_property_handle.md#物理候选的按需成员读取)已覆盖唯一键、过滤能力和来源种子。[共享聚合的输入布局和标量性质](gporca_alignment_a5_6_expression_sharing.md#共享聚合的输入布局和标量性质)已接入表达式句柄和可恢复推导。[共享聚合恢复归并前的分支列序](gporca_alignment_a5_6_expression_sharing.md#共享聚合恢复归并前的分支列序)已验证左右分支换序和排序规则冲突。[多层投影归并后的共享聚合](gporca_alignment_a5_6_expression_sharing.md#多层投影归并后的共享聚合)已覆盖内部投影和同表号置换。[聚合和过滤输入投影归并](gporca_alignment_a5_6_expression_sharing.md#聚合和过滤输入投影归并)已验证两种共享布局。[过滤输出归并](gporca_alignment_a5_6_expression_sharing.md#过滤输出归并)已验证透传列置换和不等价分支拒绝。[按原始成员匹配共享聚合](gporca_alignment_a5_6_expression_sharing.md#按原始成员匹配共享聚合)已覆盖聚合输出换序并移除逐算子恢复逻辑。[统计快照与搜索请求的布局校验](gporca_alignment_a6_output_layout.md#统计快照与搜索请求的布局校验)已统一搜索输入、CTE 和外层引用的校验。[按槽位恢复组输出布局](gporca_alignment_a6_output_layout.md#按槽位恢复组输出布局)已覆盖表达式句柄、列生命周期及规则片段。[过滤性质共享组输出布局](gporca_alignment_a6_output_layout.md#过滤性质共享组输出布局)已核对别名、缓存和修订变化。[物理候选按需读取输入绑定](gporca_alignment_a6_memo_property_handle.md#物理候选按需读取输入绑定)已覆盖请求传递和聚合字符串计价。[受限去重的候选和定价恢复](gporca_alignment_a6_memo_property_handle.md#受限去重的候选和定价恢复)已验证单步定价和统计快照变更。[采样候选与选中输入树的分段恢复](gporca_alignment_a6_memo_property_handle.md#采样候选与选中输入树的分段恢复)已验证三种采样方法。[分阶段扫描与普通过滤的定价恢复](gporca_alignment_a6_memo_property_handle.md#分阶段扫描与普通过滤的定价恢复)已验证多谓词分段搜索。[集合运算按固定布局恢复定价](gporca_alignment_a6_memo_property_handle.md#集合运算按固定布局恢复定价)已覆盖两侧窗口和候选输入。[相关 MARK 的分组与状态定价恢复](gporca_alignment_a6_memo_property_handle.md#相关 MARK 的分组与状态定价恢复)已验证构建端替换。[共享连接根的标量性质与分段预算](gporca_alignment_a5_6_expression_sharing.md#共享连接根的标量性质与分段预算)已统一连接根和分支的求值屏障检查。复制优化仅由新的热点证据启动。 |
| 4 | P0 | A5 Task 8.3，旧 4 → A5.6 E4 | **共享输入模式与公共子计划竞争**。[定长物化向量与有效位容量](gporca_alignment_a6_cte_admission.md#定长向量和有效位的块容量)已核对，[跨块追加](gporca_alignment_a6_cte_admission.md#按列向量跨块追加)已覆盖多列和宽批次。[字符串描述符和外置数据](gporca_alignment_a6_cte_admission.md#字符串描述符和外置数据)已纳入估算，覆盖[等长字符串的跨块分配](gporca_alignment_a6_cte_admission.md#等长字符串的跨块分配)和[单条超块的独占分配](gporca_alignment_a6_cte_admission.md#单条超块的独占分配)。[多列混合长度的外置字符串](gporca_alignment_a6_cte_admission.md#多列混合长度的外置字符串)已验证列换序与 LIMIT，[内联和外置混合](gporca_alignment_a6_cte_admission.md#内联和外置字符串混合)已覆盖内联边界与跨块追加。[普通和超块字符串混合](gporca_alignment_a6_cte_admission.md#普通和超块字符串混合)按端点比例估计独占分配和普通块。继续对齐 CTE 流式、缓冲、物化、重复执行和重扫的定价、准入与构造，[同一 Memo 内的重复聚合竞争](gporca_alignment_a5_6_expression_sharing.md#同一-memo-内的重复聚合竞争)已覆盖二元 UNION ALL 同序输出、低内存回退和[同资源下的双向选择](gporca_alignment_a5_6_expression_sharing.md#分组基数与共享选择)，[消费列重排](gporca_alignment_a5_6_expression_sharing.md#按消费者恢复列序)已支持等宽双射，[消费列子集和重复列](gporca_alignment_a5_6_expression_sharing.md#分组基数与共享选择)已支持纯列投影，已计入分批追加的初始化开销，已验证[跨层纯列消费](gporca_alignment_a5_6_expression_sharing.md#跨层纯列消费)，[双侧完整读取实测](gporca_alignment_a5_6_expression_sharing.md#双消费者完整读取的自适应执行)均物化，[提前停止与混合消费](gporca_alignment_a5_6_expression_sharing.md#提前停止与混合消费)已核对生产行数，[交换读取与缓冲水位](gporca_alignment_a5_6_expression_sharing.md#交换读取与缓冲水位)已核对整批读取和共享存储，[直接消费与混合读取](gporca_alignment_a5_6_expression_sharing.md#直接消费与混合读取)已核对双直接和直接加缓冲。[定长交换复制量](gporca_alignment_a5_6_expression_sharing.md#定长交换复制量)已区分交换池与共享存储。[可空字符串的交换与驻留采样](gporca_alignment_a5_6_expression_sharing.md#可空字符串的交换与驻留采样)已核对 64 字节非内联值。[等长可空字符串堆定价](gporca_alignment_a6_cte_admission.md#等长可空字符串堆定价)已按非空比例估计普通块与独占块。[直接聚合的共享输入定价](gporca_alignment_a6_cte_admission.md#直接聚合的共享输入定价)已区分全直接与物化工作量。[短前缀缓冲与混合交付定价](gporca_alignment_a6_cte_admission.md#短前缀缓冲与混合交付定价)已核对单线程逻辑写入。[长前缀与常量偏移的缓冲交付](gporca_alignment_a6_cte_admission.md#长前缀与常量偏移的缓冲交付)已核对单线程标准批次。[小批交叉连接的交付与候选保留](gporca_alignment_a6_cte_admission.md#小批交叉连接的交付与候选保留)已验证。[二元集合操作的共享聚合](gporca_alignment_a5_6_expression_sharing.md#二元集合操作的共享聚合)已扩展到 EXCEPT ALL 和 INTERSECT ALL。[多分支 UNION ALL 的共享聚合](gporca_alignment_a5_6_expression_sharing.md#多分支-union-all-的共享聚合)已验证三支和五支。[部分分支共享与组选择](gporca_alignment_a5_6_expression_sharing.md#部分分支共享与组选择)已覆盖独立分支保留及稳定选择。[共享聚合与非聚合独立分支](gporca_alignment_a5_6_expression_sharing.md#共享聚合与非聚合独立分支)已验证常量、扫描和连接。[共享聚合候选的行数排序](gporca_alignment_a5_6_expression_sharing.md#共享聚合候选的行数排序)已覆盖大小表竞争及统计缺失。[嵌套 CTE 的初始计划与排序回推](gporca_alignment_a6_cte_admission.md#嵌套-cte-的初始计划与排序回推)已验证 16 层重复引用。[连续延迟准入的嵌套种子](gporca_alignment_a6_cte_admission.md#连续延迟准入的嵌套种子)已核对三档模型上限至 16 层。[流式 LIMIT 与 UNION ALL 的交付批量](gporca_alignment_a6_cte_admission.md#流式-limit-与-union-all-的交付批量)已核对单线程缓冲前缀。[跨越首条生产流水线的长前缀](gporca_alignment_a6_cte_admission.md#跨越首条生产流水线的长前缀)已验证两分支的单缓冲和混合读取。[多分支流水线的交付成本](gporca_alignment_a6_cte_admission.md#多分支流水线的交付成本)已核对三分支混合批量和四分支后续边界。[首批偏移与缓冲前缀](gporca_alignment_a6_cte_admission.md#首批偏移与缓冲前缀)已核对四种单线程计划。[紧凑共享与独立聚合分支](gporca_alignment_a5_6_expression_sharing.md#紧凑共享与独立聚合分支)已验证不同布局分支混排后的候选和执行。[共享聚合的分支过滤](gporca_alignment_a5_6_expression_sharing.md#共享聚合的分支过滤)已覆盖不同 HAVING、换序投影后的过滤和单侧过滤。[按生产者位置识别聚合共享布局](gporca_alignment_a5_6_expression_sharing.md#按生产者位置识别聚合共享布局)已核对等宽和仅输出键的分支。[同一集合下的多组共享](gporca_alignment_a5_6_expression_sharing.md#同一集合下的多组共享)已验证三组生产者与独立分支。[共享组合的跨布局排序](gporca_alignment_a5_6_expression_sharing.md#共享组合的跨布局排序)已核对节省量、同分和延迟发布。[嵌套共享的 Memo 容量和深度](gporca_alignment_a5_6_expression_sharing.md#嵌套共享的-memo-容量和深度)已覆盖三层共享、外层投影及消费端过滤。[共享候选发布前的容量变化](gporca_alignment_a5_6_expression_sharing.md#共享候选发布前的容量变化)已验证直接提交与中断恢复。[共享候选生成后新增祖先](gporca_alignment_a5_6_expression_sharing.md#共享候选生成后新增祖先)已核对深度边界。[嵌套交叉连接的流式批次和右侧物化](gporca_alignment_a6_cte_admission.md#嵌套交叉连接的流式批次和右侧物化)已验证单线程交付与阶段恢复。[同一流水线内的不等宽批次](gporca_alignment_a6_cte_admission.md#同一流水线内的不等宽批次)已核对窗口边界和剪枝。[小批缓存与流式提前停止](gporca_alignment_a6_cte_admission.md#小批缓存与流式提前停止)已核对单线程定长交叉连接。[交叉连接输出的缓存类型检查](gporca_alignment_a6_cte_admission.md#交叉连接输出的缓存类型检查)已验证投影前的嵌套列。[交叉连接的短尾批与提前停止范围](gporca_alignment_a6_cte_admission.md#交叉连接的短尾批与提前停止范围)已核对物化边界和独立分支。[并发缓冲与依赖读者](gporca_alignment_a6_cte_admission.md#并发缓冲与依赖读者)已核对双线程多路交付、交叉连接依赖及两种溢写路径。[单读者并发预读](gporca_alignment_a6_cte_admission.md#单读者并发预读)已区分已发布批次、待排序批次与读者持有的向量。[嵌套交叉连接的读者依赖](gporca_alignment_a6_cte_admission.md#嵌套交叉连接的读者依赖)已核对工作表与共享存储同时驻留。[交叉连接构建端的列存储块](gporca_alignment_a6_cte_admission.md#交叉连接构建端的列存储块)已核对构建块与 CTE 条件内存的分工。[共享聚合上方的计算投影](gporca_alignment_a5_6_expression_sharing.md#共享聚合上方的计算投影)已覆盖分支各自计算、换序与外层过滤。[保留独立的嵌套集合分支](gporca_alignment_a5_6_expression_sharing.md#保留独立的嵌套集合分支)已验证外层聚合共享与内层 EXCEPT ALL 共存。[共享多层分组聚合](gporca_alignment_a5_6_expression_sharing.md#共享多层分组聚合)已覆盖内层分组、输出换序及顺序敏感反例。[嵌套集合的局部共享位置](gporca_alignment_a5_6_expression_sharing.md#嵌套集合的局部共享位置)已核对内外四个生产者同时胜出。[沿集合子边跨层共享聚合](gporca_alignment_a5_6_expression_sharing.md#沿集合子边跨层共享聚合)已覆盖二元根下的嵌套 ALL 路径。[多输入集合的共同祖先与候选排名](gporca_alignment_a5_6_expression_sharing.md#多输入集合的共同祖先与候选排名)已覆盖局部重复组与跨层重复组并存。[继续共享已改写集合中的剩余聚合](gporca_alignment_a5_6_expression_sharing.md#继续共享已改写集合中的剩余聚合)已验证二路和三路集合中的三组连续共享。[集合之间的投影与列绑定](gporca_alignment_a5_6_expression_sharing.md#集合之间的投影与列绑定)已覆盖换序、计算与安全屏障。[交叉连接构建端的整批和短尾批](gporca_alignment_a6_cte_admission.md#交叉连接构建端的整批和短尾批)已验证缓冲窗口边界。[重复短探测批的缓冲窗口](gporca_alignment_a6_cte_admission.md#重复短探测批的缓冲窗口)已核对周期内切片和跨周期前缀。[上层交叉连接的周期输入](gporca_alignment_a6_cte_admission.md#上层交叉连接的周期输入)已覆盖单批构建端与首尾切片。[嵌套生产者的读者归属与缓冲池](gporca_alignment_a6_cte_admission.md#嵌套生产者的读者归属与缓冲池)已核对双层依赖和前缀隔离。[保留嵌套集合运算上方的过滤](gporca_alignment_a6_cte_admission.md#保留嵌套集合运算上方的过滤)已验证跨分支聚合共享。[跨嵌套去重分组共享聚合](gporca_alignment_a6_cte_admission.md#跨嵌套去重分组共享聚合)保留内层去重和外层重复行。[保留集合上方的分组聚合](gporca_alignment_a6_cte_admission.md#保留集合上方的分组聚合)覆盖 DISTINCT 参数及过滤。[穿过连接定位集合输入](gporca_alignment_a6_cte_admission.md#穿过连接定位集合输入)已验证列绑定和独立输入。[在双侧集合输入的连接根发布共享候选](gporca_alignment_a6_cte_admission.md#在双侧集合输入的连接根发布共享候选)已覆盖内连接和交叉连接。[保留连接直接输入的投影绑定](gporca_alignment_a6_cte_admission.md#保留连接直接输入的投影绑定)已验证两侧列序及混合输入。[客户端选中连接共享聚合](gporca_alignment_a6_cte_admission.md#客户端选中连接共享聚合)已验证预算和开关对照。[连接两侧独立过滤与投影链](gporca_alignment_a6_cte_admission.md#连接两侧独立过滤与投影链)已核对 HAVING 及客户端重放。[外连接及半连接和反连接共享聚合](gporca_alignment_a6_cte_admission.md#外连接及半连接和反连接共享聚合)已验证 NULL 和保留侧，[带过滤半连接和反连接的预算归因](gporca_alignment_a6_cte_admission.md#带过滤半连接和反连接的预算归因)已定位到前沿扫描，[按可比较计划分组](gporca_alignment_a6_cte_admission.md#按可比较计划分组)后两种剪枝模式均在原预算内完成。[嵌套连接的直接聚合输入](gporca_alignment_a6_cte_admission.md#嵌套连接的直接聚合输入)已验证固定执行，[按表达式校验共享资格](gporca_alignment_a6_cte_admission.md#按表达式校验共享资格)后客户端选中共享计划。[多批构建端叠加周期输入](gporca_alignment_a6_cte_admission.md#多批构建端叠加周期输入)已覆盖等宽探测尾段。[非相关 MARK 连接两侧共享聚合](gporca_alignment_a6_cte_admission.md#非相关 MARK 连接两侧共享聚合)已验证三值语义和客户端选优。[多路 UNION ALL 的共享读者与保留内存](gporca_alignment_a6_cte_admission.md#多路 UNION ALL 的共享读者与保留内存)已对照三路和五路实际交付。[比较连接两侧的缓冲读者与工作表](gporca_alignment_a6_cte_admission.md#比较连接两侧的缓冲读者与工作表)已验证哈希及嵌套循环构建依赖。[分组聚合直接交付与有序投影](gporca_alignment_a6_cte_admission.md#分组聚合直接交付与有序投影)已核对混合读取和顺序求值。[单读者全量缓冲与向量容量](gporca_alignment_a6_cte_admission.md#单读者全量缓冲与向量容量)已核对全量过滤及字符串容量。[区分独立构建输入与交换依赖](gporca_alignment_a6_cte_admission.md#区分独立构建输入与交换依赖)已核对独立扫描和嵌套连接。[独立交换的生产者链](gporca_alignment_a6_cte_admission.md#独立交换的生产者链)已核对两层和三层独立输入。[多列非相关 MARK 的共享候选](gporca_alignment_a6_cte_admission.md#多列非相关-mark-的共享候选)已核对行比较与客户端选优。[去重差集与交集两侧的聚合共享](gporca_alignment_a6_cte_admission.md#去重差集与交集两侧的聚合共享)已验证连接路径及外层重复行。[重复构建尾批的扫描方向](gporca_alignment_a6_cte_admission.md#重复构建尾批的扫描方向)已核对等宽、两侧换向和上层切片。待补其他小批来源、复杂依赖下的峰值及更一般的公共祖先。 |
| 6 | P1 | A5 Task 8.5，旧 6 | **完成算子族、规则和入口迁移**。[常量 VALUES](gporca_alignment_a5_family_audit.md#常量-values)及[含原生关系输入的动态 VALUES](gporca_alignment_a5_family_audit.md#动态-values)已接入。[主键查找与固定扫描入口](gporca_alignment_a5_family_audit.md#主键查找与固定扫描入口)已核对，[三种扫描候选的成本排序与重放](gporca_alignment_a5_family_audit.md#三种扫描候选的成本排序与重放)已通过受控对照，[RocksDB 同场验证](gporca_alignment_a5_family_audit.md#rocksdb-同一主键过滤的三种扫描)通过，修复[主键查找保留输出](gporca_alignment_a5_family_audit.md#主键查找的保留输出)。规则 41 已覆盖二元 UNION ALL 下重复聚合。[共享聚合按成员恢复查重](gporca_alignment_a5_6_expression_sharing.md#共享聚合按成员恢复查重)已覆盖两种输出布局。按活跃矩阵核对 Join、Aggregate、Order/TopN、SetOp、Window、Sample、TopKey、相关/CTE/递归、共享和扩展入口，逐项补齐规则 38、41 其余适用域。 |
| 3 | P1 | A5.6 E1–E3，含旧 5 的标量部分 | **同算子公共子表达式消除与定价**。Projection、Aggregate 已接入共享候选，[Memo 直接登记](gporca_alignment_a5_6_cse_planning_work.md)已减少临时组。[排除无法成对的表达式](gporca_alignment_a5_6_cse_planning_work.md#可见性检查排除无法成对的表达式)已减少计数工作。[短串分段计时](gporca_alignment_a5_6_cse_planning_work.md#短串落选候选的分段耗时)定位到统计推导和种子处理，[同一优化上下文复用种子的逻辑统计](gporca_alignment_a5_6_cse_planning_work.md#同一优化上下文复用种子的逻辑统计)已通过定向检查。[聚合候选复用输入列统计](gporca_alignment_a5_6_cse_planning_work.md#聚合候选复用输入列统计)已降低必需工作量。[外层共享后的内层求值域](gporca_alignment_a5_6_cse_planning_work.md#外层共享后的内层求值域)已增加单层候选对照。[代表投影复用组统计](gporca_alignment_a5_6_cse_planning_work.md#代表投影复用组统计)已减少重复推导。[聚合压缩和分区的根条件](gporca_alignment_a5_6_cse_planning_work.md#聚合压缩和分区的根条件)已跳过不适用的规则，[无过滤来源的聚合绑定](gporca_alignment_a5_6_cse_planning_work.md#无过滤来源的聚合绑定)已避免复制过滤片段。[单行过滤绑定对照](gporca_alignment_a5_6_cse_planning_work.md#单行过滤绑定对照)已消除仅由已有扫描条件触发的生成。[物理候选只读表达式估计](gporca_alignment_a5_6_cse_planning_work.md#物理候选只读表达式估计)已减少统计复制，[聚合准备耗时](gporca_alignment_a5_6_cse_planning_work.md#代表输入与选中输入的聚合准备耗时)占增量约 13%–14%，[阶段切换追踪](gporca_alignment_a5_6_cse_planning_work.md#阶段切换时的聚合种子)发现旧版本重复生成种子，已[推迟到刷新根组](gporca_alignment_a5_6_cse_planning_work.md#后续阶段在刷新根组时生成种子)。[客户端复测](gporca_alignment_a5_6_cse_client_measurement.md#推迟后续阶段种子后的客户端复测)六组两轮均低于规划预警线，[单行投影的内存选择边界](gporca_alignment_a5_6_expression_sharing.md#单行投影的内存选择边界)已覆盖两种剪枝模式，[分析与生成共用输入列索引](gporca_alignment_a5_6_cse_planning_work.md#分析与生成共用输入列索引)已减少一次建表。[索引复用后复测](gporca_alignment_a5_6_cse_client_measurement.md#输入列索引复用后的客户端复测)中 Unicode 第二轮触发规划预警，[物理规划分段](gporca_alignment_a5_6_cse_planning_work.md#索引复用后的物理规划分段)指向短串的候选准备与单行过滤的统计派生及过滤生成。[组快照复测](gporca_alignment_a5_6_cse_client_measurement.md#代表输入复用组快照后的客户端复测)两轮未重现预警，短查询相对开销仍高。[投影种子复用](gporca_alignment_a5_6_cse_planning_work.md#同一请求复用投影种子的准备结果)已减少正式准备工作，[普通模板与数据源请求](gporca_alignment_a5_6_cse_planning_work.md#区分普通模板和数据源请求)已分开处理，[两轮复测](gporca_alignment_a5_6_cse_client_measurement.md#投影种子复用后的客户端复测)仍有短查询相对开销。[槽位映射合并后的复测](gporca_alignment_a5_6_cse_client_measurement.md#槽位映射合并后的客户端复测)仍有短串和单行过滤规划开销，长串聚合收益变化集中在计算投影。[共享规则根条件](gporca_alignment_a5_6_cse_planning_work.md#共享规则绑定前的根条件)已减少无效绑定。[根条件后的客户端复测](gporca_alignment_a5_6_cse_client_measurement.md#共享规则根条件后的客户端复测)将短查询增量定位到物理规划，[候选构建分段](gporca_alignment_a5_6_cse_planning_work.md#根条件后的候选构建分段)显示短串增量集中于统计估计，过滤还涉及下推重访。[非代表成员的基线推导](gporca_alignment_a5_6_cse_planning_work.md#非代表成员的基线推导)已按输入身份区分重复估计和输入变化。[绑定常量的表示差异](gporca_alignment_a5_6_expression_sharing.md#绑定常量的表示差异)已修复有符号零和嵌套区间误共享。[聚合过滤槽](gporca_alignment_a5_6_expression_sharing.md#聚合过滤槽的表达式身份)与 CSE 统一判等。[完整聚合](gporca_alignment_a5_6_expression_sharing.md#完整聚合的嵌套排序规则)检查参数、过滤和排序键中的嵌套排序规则。[窗口分区、排序与求值槽](gporca_alignment_a5_6_expression_sharing.md#窗口分区排序与求值槽)已统一判等。已验证动态 ROWS 帧和参数内排序。[RANGE 边界与易变排序键](gporca_alignment_a5_6_expression_sharing.md#range-边界与易变排序键)已分离独立偏移量并保留端点转换。[表达式屏障中的子树](gporca_alignment_a5_6_expression_sharing.md#表达式屏障中的子树)已阻止跨屏障提取并保留外部共享。[投影分支中的整批引用](gporca_alignment_a5_6_expression_sharing.md#投影分支中的整批引用)已区分 COALESCE 首参数及后续切片。[投影与条件筛选的布尔求值域](gporca_alignment_a5_6_expression_sharing.md#投影与条件筛选的布尔求值域)已覆盖 AND、OR 投影及 WHEN 条件。[嵌套布尔投影的求值与选择](gporca_alignment_a5_6_expression_sharing.md#嵌套布尔投影的求值与选择)已覆盖单层和八层探针的剪枝对照。[内联 FILTER](gporca_alignment_a5_6_expression_sharing.md#无分组聚合的内联过滤条件)已排除仅靠 AND、OR 首项位置建立的共享候选。[聚合快照复用后的客户端复测](gporca_alignment_a5_6_cse_client_measurement.md#聚合快照复用后的客户端复测)两轮确认长串聚合与 Unicode 留出收益。[首个 WHEN 的整批布尔求值](gporca_alignment_a5_6_expression_sharing.md#首个-when-的整批布尔求值)已核对 NOT 和两种 NULL 检查。[常量 NULL 向量](gporca_alignment_a5_6_expression_sharing.md#常量-null-向量与函数参数短路)已覆盖原生 CSE 与 CBO 的参数短路。[原生与 Memo 的条件求值](gporca_alignment_a5_6_expression_sharing.md#原生与-memo-的条件求值)已核对 WHEN、FILTER 和投影的初始求值及第 26 批自适应换序。[定长投影的中间向量](gporca_alignment_a5_6_expression_sharing.md#定长投影的中间向量)已核对三层 sign 的独立和共享缓冲区。[嵌套大小写转换](gporca_alignment_a5_6_expression_sharing.md#嵌套大小写转换的字符串堆)已核对直接列输入及[连续转换](gporca_alignment_a5_6_expression_sharing.md#连续大小写转换的输入宽度)的扫描、向量和字符串堆。[聚合参数与过滤器](gporca_alignment_a5_6_expression_sharing.md#聚合参数与过滤器的连续转换)已核对连续扫描及共享扣减。[窗口阶段](gporca_alignment_a5_6_expression_sharing.md#窗口阶段的连续转换)已核对连续转换的槽位计费及中断恢复。[跨投影统计](gporca_alignment_a5_6_expression_sharing.md#跨投影的大小写转换统计)已验证 ASCII 长度和 Unicode 上界。[长度向量与共享字符串](gporca_alignment_a5_6_expression_sharing.md#长度向量与共享字符串同时驻留)已核对相邻投影单线程及双线程驻留和受限重试。[条件投影](gporca_alignment_a5_6_expression_sharing.md#条件投影的结果向量)已核对 CASE 和 COALESCE 输出向量及字符串堆引用。[纯引用投影](gporca_alignment_a5_6_expression_sharing.md#纯引用投影的字典生命周期)已验证字典复用、替换及重置释放。[跨流水线的条件内存](gporca_alignment_a5_6_expression_sharing.md#跨流水线的条件内存)已区分投影峰值、输出存活量与持久分量。[六类阻塞算子](gporca_alignment_a5_6_expression_sharing.md#阻塞算子的执行与取消)已核对单线程、双线程、中断释放及固定树重试。[单线程外排](gporca_alignment_a5_6_expression_sharing.md#单线程外排的投影缓冲区)已核对实际磁盘占用及投影释放。[分组聚合复用过滤槽](gporca_alignment_a5_6_expression_sharing.md#分组聚合复用过滤槽)已覆盖普通与 DISTINCT 输入。[聚合参数按物理槽识别重复计算](gporca_alignment_a5_6_expression_sharing.md#聚合参数按物理槽识别重复计算)已核对同一聚合及不同聚合间的复用。[按排序聚合的实际投影复用输入](gporca_alignment_a5_6_expression_sharing.md#按排序聚合的实际投影复用输入)已覆盖参数兼作排序键和独立排序键。[公共表达式分析与共享位置的单步恢复](gporca_alignment_a5_6_expression_sharing.md#公共表达式分析与共享位置的单步恢复)已核对条件求值与多候选。[E1–E3 同域清单已关闭](gporca_alignment_a5_6_expression_sharing.md#聚合输入的整批计价)，含求值域、临时列和固定候选定价。跨算子扩展归 #7，产品复验归 #9。短查询归因已结束。 |
| 5 | P1 | A5 Task 8.4，旧 5 余项及 A5.6 E5 | **聚合与标量工作量、等价规范化**。[同一绑定复用输入统计](gporca_alignment_a5_count_statistics_bounds.md#同一绑定的聚合输入统计)已验证。[受限 DISTINCT 分组键定价](gporca_alignment_a5_limited_distinct.md#阈值处的分组键投影定价)已统一直接键的批次成本，原 DISTINCT 23 份普通 SQL 文件通过。[按选中输入批量计算聚合工作](gporca_alignment_a5_limited_distinct.md#按选中输入批量计算聚合工作)已覆盖小批直接键和受限停止估算。[切片输入的聚合批数](gporca_alignment_a5_limited_distinct.md#切片输入的聚合批数)已核对首批停止和完整读取。[E5 限定域已关闭](gporca_alignment_a5_6_expression_sharing.md#公共因子和等值传递)。[聚合工作量及 AVG 原门](gporca_alignment_a5_avg_sum_cost_audit.md#聚合工作量及原门复核)保留实测误选和产品验收要求。 |
| 7 | P2 | A5.6 E6–E8 | **按实测深化共享**。分别评估算子内临时槽、跨算子计算位置、标量 Memo。每项提交实现与验收或同口径证伪记录，未决继续开放。 |
| 8 | 随切片验证 | A6 Task 9，旧 7 | **候选覆盖和剪枝证明**。[剪枝前沿的成本下界检查](gporca_alignment_a6_q16_physical_work_attribution.md#剪枝前沿的成本下界检查)已加入。[三表链中断恢复](gporca_alignment_a6_late_binding_barrier_resume.md#已有前序方案时的-join-中断恢复)覆盖两阶段和三阶段，16 种组合均通过两次固定计划执行，恢复 Join 的八组与无剪枝对照成本一致。[三种扫描候选的成本排序与重放](gporca_alignment_a5_family_audit.md#三种扫描候选的成本排序与重放)覆盖六种排序和两组能力与代价对照，剪枝开关两侧的胜者与成本一致。[真实主键过滤](gporca_alignment_a5_family_audit.md#rocksdb-同一主键过滤的三种扫描)覆盖命中、缺失与空值。穷举对照子顺序、统计对、阶段、属性、归并与剪枝。[原 Q16 两种剪枝模式和 DISTINCT 整份文件已通过](gporca_alignment_a6_q16_physical_work_attribution.md#复用子组的列校验与输出收集)。保留 300000 回归门，[物化 CTE](gporca_alignment_a5_avg_sum_cost_audit.md#物化-cte-的聚合输入非空性)已生成共享计数候选，[第 133 行的父前沿支配条件已核实](gporca_alignment_a5_avg_sum_cost_audit.md#投影中的批量引用与共享计数前沿)，[整数 AVG 共享终结精度已修复](gporca_alignment_a5_avg_sum_cost_audit.md#整数-avg-共享终结精度)，[固定宽度 DECIMAL 的舍入和溢出已修复](gporca_alignment_a5_avg_sum_cost_audit.md#固定宽度-decimal-的终结精度和溢出)，[固定计划平衡重放](gporca_alignment_a5_avg_sum_cost_audit.md#avg-固定计划平衡重放)发现大表共享 SUM 漏选，[定长投影结果已计入条件内存](gporca_alignment_a5_avg_sum_cost_audit.md#定长投影结果的条件内存)，[完美哈希更新与投影启动已分开计价](gporca_alignment_a5_avg_sum_cost_audit.md#完美哈希的有效性更新和投影启动)，继续校准并发与多状态成本，[逐条复验](gporca_alignment_a5_avg_sum_cost_audit.md#avg-文件逐条复验)的 12 条结果均正确，开发 CBO 仍有 12 条计划形状差异，[标量 AVG 固定回放](gporca_alignment_a5_avg_sum_cost_audit.md#单个标量-avg-的固定计划回放)支持保留原生路径，[无分组终结投影启动](gporca_alignment_a5_avg_sum_cost_audit.md#无分组整数-avg-的终结投影启动成本)已修正 128 行误选，[Join 枚举复用扫描组](gporca_alignment_a6_late_binding_barrier_resume.md#join-枚举复用扫描组)已将链式穷举扩至五表。[相同峰值的候选](gporca_alignment_a5_6_expression_sharing.md#相同峰值的候选保留)已覆盖不同存活量和父预算反例。[已选孩子的成本下界与生产者重优化](gporca_alignment_a6_late_binding_barrier_resume.md#已选孩子的成本下界与生产者重优化)已核对五组连接查询和 CTE 反例。随变更核对候选集合、胜者和安全剪枝依据。回调与指针写入成本仅在影响决策的实测证据出现后校准。 |
| 9 | 接口稳定后 | A6 Task 9–10，旧 8 | **产品、成本与资源验收**。保留 wide_aggregate 的 CSE 规划预警，下一次产品验收按原门限复核。验证 CBO、默认和配置路径、并行、取消、重绑定、错误恢复、峰值、spill、偏斜及 LIMITED_DISTINCT 停止位置。 |
| 10 | A5/A6 关闭前 | A6 Task 10，旧 9 | **独立提交树构建与整体审查**。核对覆盖矩阵、旧代码退出、审查发现和最终远端。 |
| 11 | 随切片登记，最后关闭 | A7，旧 10 | **来源、许可、平台和依赖**。核对来源、声明、C++17、依赖闭包及目标平台。默认切换另行决定。 |

### 已有切片证据与未决边界

以下各切片的预算结果对应当时的实现。Q16 原 300000 额度的两种剪枝模式均已通过，见[当前回归](gporca_alignment_a6_q16_physical_work_attribution.md#sample-与-limited-distinct-的选中统计)。

[晚到绑定跨无关 Memo 修订继续收尾](gporca_alignment_a6_late_binding_barrier_resume.md)在当前 Group Job 保留经验证的待处理成员和孩子闭包。局部交错的根任务执行 5→3。后续待派发窗口 4→3，同组并发请求的在途任务数 2→1。固定预算对照仍未通过，保留完整闭包与原预算门。

[初始表达式探索复用已完成的孩子闭包](gporca_alignment_a6_expression_child_barrier.md)在所属组新增成员时保留已经验证的孩子闭包，初始表达式任务执行 4→3。

[ROW_NUMBER 扫描候选只构造一次](gporca_alignment_a6_row_number_single_capture.md)移除了插入阶段的重做，并拒绝同类型列的错误置换。146 项定向及相邻检查通过。

[TopKey 候选只执行一次原生改写](gporca_alignment_a6_top_key_single_capture.md)移除第二份片段、改写和候选捕获。聚合参数绑定数据复制 4→2，141 项定向及相邻检查通过，Q16 原预算门仍开放。

[从 Memo 读取物理候选的列坐标](gporca_alignment_a6_memo_slot_mapping.md)已验证恒等坐标无需构造数组，实际换序继续读取归并路径。完整 Q16 减少 8255 个可选生成工作单位，九项对照一致，原预算门仍开放。

[从选中孩子读取函数列统计](gporca_alignment_a6_selected_function_columns.md)已在函数元数据准备和完美哈希范围判定中读取选定孩子的冻结列统计。完整 Q16 减少 5418 个可选生成工作单位和 17245 个必需工作单位，九项对照一致。

[聚合 FILTER 的状态更新与 DISTINCT 重放估价](gporca_alignment_a6_aggregate_filter_work.md)已按所选输入统计分离谓词求值、通过行更新和去重重放，8 项定向及相邻检查通过。

[普通哈希主表的键工作](gporca_alignment_a6_hash_grouping_key_work.md)按各分组集合的原始行和 DISTINCT 回灌行分别计价，并与执行共用普通 sink 的跳过判定。18 项定向及相邻检查通过，原计划门仍开放。

[周期键的采样偏差修复](gporca_alignment_a6_distinct_sample_phases.md)让分层采样位置随追加行变化，降低普通哈希聚合上游组数低估，5 项定向及相邻检查通过。局部状态量、归并扫描和重复状态的 combine 计价仍待校准。

[普通哈希聚合按 grouping set 估算容量](gporca_alignment_a6_hash_grouping_sets_memory.md)复用所选计划对各 set 的冻结组数，避免每张表重复使用全算子的总组数。17 项定向及相邻检查通过。组数估计已接入源键可空性，覆盖实际含 NULL、重复和空集合，17 项定向及相邻检查通过。

[统计来源登记前置修复](gporca_alignment_a6_statistics_registration.md)已分离CTE登记与派生缓存，并保证登记失败后持续拒绝；其余统计生命周期根因与第1–6项继续开放。

[统计生命周期切片](gporca_alignment_a6_statistics_lifetime.md)进一步接通组依赖失效、回滚实例身份和固定选择的实际来源证明；47项定向通过。该切片尚未处理来源登记全Memo扫描，后续见下方来源索引切片；完整第1–6项仍开放。

[CostContext复用身份切片](gporca_alignment_a6_reused_statistics_identity.md)已拒绝12组错配帧，并保留合法重复复用；48项定向通过，完整CBO765通过/1个原Q16失败，完整第1–6项仍开放。

[物理候选按请求槽位校验](gporca_alignment_a6_native_request_output_slots.md)借用 Memo 输出布局，保留类型、collation 及完整候选输出。69 项定向及相邻检查通过。

[完美哈希聚合复用已传播的分组键范围](gporca_alignment_a6_aggregate_dense_range_reuse.md)消除了稳定直接键的重复统计读取。Q16 完整搜索可选工作 366651→361453，九项对照一致。

[聚合和 Window 按 Memo 列依赖准备函数统计](gporca_alignment_a6_local_stat_columns.md)复用子统计请求的读取槽。Q16 完整搜索可选工作 361453→361090，九项对照一致。

[当前 Q16 物理候选工作归因](gporca_alignment_a6_q16_physical_work_attribution.md)核实两种预算截断都已登记 728 个逻辑候选，物理准备和可选收尾解释约 5.2 万单位差额。优先减少这两处重复的布局读取及成本准备。

[当前Q16工作归因](gporca_alignment_a6_q16_current_work.md)记录完整诊断533539工作及与前基线相同的打印候选/成本DAG；原300000门仍开放。回调外生成与上下文类工作占主要部分，继续第1/2项职责和流程改造，不以几个静态预检查代替。

[组级局部闭包证明](gporca_alignment_a6_group_dependency_completion.md)已将探索完成依赖纳入Memo会话状态：无关变化保留局部EXPLORED，物理实现/优化请求仍失效，全局、动态与限额路径保守重试。定向73通过，最终完整CBO767通过/1个原Q16失败；Q16诊断536055工作，比前基线增加2516，打印图与成本DAG保持，无Q16提速声明。首轮SYSTEM SAMPLE固定种子比较曾失败、隔离及最终轮通过，其不稳定性继续跟踪。完整第1–6项保持开放。

[Memo表达式句柄与原生性质读取](gporca_alignment_a6_memo_property_handle.md)已替代保证谓词/hint/蕴含检查的只读树往返，冷读取无关函数状态复制1→0；原生树和Memo共享同一谓词推导算法。性质14项、原生37项通过，完整CBO768通过/1个原Q16失败；完整诊断535805工作，比前纪元减少250，打印图及成本DAG保持。其他规则/函数/成本准备的完整接口迁移及第1–6项继续开放。

[Q16细分归因](gporca_alignment_a6_work_scope_attribution.md)已用scope及成功计数调用点核对：工作总量535805及九项打印对照保持，应用键60451 CONTEXT、统计键45728 CONTEXT、候选准备55063 GENERATE和最终化55314 GENERATE均有边界证据。准备中槽映射19004、输出列组装9932，据此推进下述组输出布局读取；调用次数不作为重复最终化的证明。完整第1–6项继续开放。

[组输出布局统一读取](gporca_alignment_a6_output_layout.md)已提供借用当前代表类型及原始绑定的Memo接口，原生准备与性质句柄共同消费，真实别名映射及结果复制仍计费。宽输出读取实际RED128→不超过64；20项定向、37项原生相邻通过。完整CBO769通过/2失败/0跳过：原Q16门及历史SYSTEM SAMPLE不一致；SAMPLE单项通过，关闭CBO的原生公共API控制20对中也有1对不一致，具体竞态仍开放。Q16完整诊断524976，比535805减少10829生成工作，九项打印图/成本对照保持。完整第1–6项继续开放。

[归并代表、历史规范化与坐标事实](gporca_alignment_a6_binding_history.md)已实现：退役表达式保留代表链，成功绑定历史在完整规范化后整体替换；Memo维护父槽映射事实，供历史、借用布局及去重共用。真实RED为重复生成3→2及64列268 CONTEXT超过64上限；多级链、归并失败恢复、停止重试和新孩子控制通过。73项相邻通过，完整CBO772通过/1个原Q16失败。Q16完整诊断542005，九项打印图/成本对照保持，但比前纪元524976增加17029，不宣称提速；原预算两种剪枝及DISTINCT/AVG门继续开放。非恒等/opaque别名、阶段与完整闭包，应用/统计键及来源扫描的生命周期职责继续待办，完整第1–6项未关闭。

[应用依赖生命周期](gporca_alignment_a6_application_lifetime.md)已区分本组成员与传递性质版本，保留无关变化下的应用签名，完成记录及生成历史补齐回滚实例身份。76项定向/相邻通过，完整CBO775通过/1个原Q16失败/0跳过。Q16完整诊断542005→536947、九项打印图/成本对照保持；原300000预算两种剪枝均仍耗尽，统计键、来源扫描、完整探索闭包与第1–6项继续开放。

[来源登记所有权与回滚发布](gporca_alignment_a6_source_registry.md)已接入Memo实际来源索引，普通表达式变化不再触发全Memo登记扫描；补齐归并恢复的逻辑epoch通知与原生表查找回调后的发布检查。4项新控制、93项相邻通过，冻结780项分批结果779通过/1个原Q16失败/0跳过。原可选工作536947及原预算失败保持；受控旧登记方法的必需工作341808→329556。首次热中止中的TopKey取消间歇失败仍保留，孤立及分批通过不关闭该问题；统计键、完整接口和第1–6项继续开放。

[规则查询级统计服务](gporca_alignment_a6_rule_statistics_service.md)已接通规则、生产物理候选与搜索共用的统计实例，移除压缩/分区/CTE键每绑定临时服务；历史命中前验证作用域，保留固定孩子统计与组统计隔离。4项新控制、111项相邻通过；冻结784项分批为783通过/1个原Q16失败/0跳过。Q16九项打印图/成本对照保持，必需工作329556→297563；原可选工作536947及300000门失败不变。统计键图遍历、原生准备往返、完整接口及第1–6项继续开放。

[范围分区只读Memo输入](gporca_alignment_a6_partition_read_handle.md)已移除分区元数据准备中的绑定树复制，原生树与Memo表达式句柄共用范围算法，逐边转换选定孩子的别名列坐标。真实复制RED1→0，69项定向、原生快速4项/慢1项通过；冻结785项完整CBO为783通过/2失败/0跳过，保留原Q16预算及历史SYSTEM SAMPLE不一致。Q16九项打印图/成本对照、必需297563与可选536947工作保持；每绑定统计键、其余原生准备往返及完整第1–6项继续开放。

[统计历史的隐式来源实例](gporca_alignment_a6_statistics_history_identity.md)已补齐：失败返回和异常回滚后，producer组/表达式数字ID复用但实例不同，旧历史不再跳过当前来源。真实RED仅观察7，修复后重读9；110项定向/相邻通过，冻结786项完整CBO为785通过/1个原Q16失败/0跳过。Q16九项打印图/成本对照保持，必需297563不变，可选536947→538765，上下文增加1818，不宣称提速；原预算、完整依赖生命周期及第1–6项继续开放。

[查询级统计依赖证明与类型化历史](gporca_alignment_a6_statistics_dependency_handles.md)已完成切片验收：查询服务持有精确依赖证明，规则历史借用类型化引用，移除每绑定的规则层统计图序列化。真实RED为39项CONTEXT超过12上限；两个新增用例及112项相邻检查通过，完整788项为787通过/1个原Q16失败/0跳过。Q16九项图/成本对照保持，可选工作538765→498772（减少39993），必需297563→300207；原预算两种剪枝、DISTINCT431及AVG38仍失败。全局统计探索保护和完整依赖生命周期继续待办，不关闭第1/2项或完整第1–6项。

[统计探索完成的来源依赖](gporca_alignment_a6_statistics_exploration_completion.md)已完成所列切片验证：完整规则应用提供统计来源证明，Memo会话持有辅助依赖并继承孩子/成员证明，复用前检查查询作用域及CTE实际定义所有者。两组真实RED分别为88项CONTEXT及查询结束未拒绝、存活producer下定义替换仍只读取7；最终新控制3项、相邻133项通过，791项完整CBO为789通过/原Q16与历史SYSTEM SAMPLE失败、0跳过。Q16九项图/成本保持，可选498772→492261、必需300207→308518，不宣称提速；原预算两种剪枝、DISTINCT431及AVG38仍失败。完整第1/2项及第1–6项继续开放。

[Memo回滚后的任务、状态与来源身份](gporca_alignment_a6_memo_revision_identity.md)已完成所列切片验证：Memo持有可随原子回滚恢复的当前状态revision，单调分配器不回退；任务、全局完成状态及请求共同消费该身份，统计快照继承实际CTE定义所有权。两种依赖模式10处实际RED已转绿，原失败归并保留请求合同不放宽；9项定向、135项相邻通过，完整792项为791通过/原预算失败、0跳过。九项图/成本对照及可选492261/必需308518保持，原预算两种剪枝、DISTINCT431与AVG38继续失败。其余生命周期与接口审计及完整第1–6项仍开放。

[物理配方回滚身份](gporca_alignment_a6_physical_revision_identity.md)已验证：实际seed配方在旧表达式退出且数字版本相同后仍被接受，两处RED转绿；配方共同登记/复用/读取、provider缓存及已有版本检查的读取/回调消费Memo revision。23目标构建、3项定向和116项相邻通过，完整793项为792通过/原Q16预算失败、0跳过；九项图/成本对照及可选492261/必需308518保持。原预算两剪枝、DISTINCT431/AVG38、包装器前置读取与完整第1–6项仍开放。

[回滚后排队的组任务](gporca_alignment_a6_queued_group_rollback.md)已验证。组探索与组实现 Job 先核对原组身份，再解析当前归并关系。已删除与复用槽位的实际反例转绿，12 项定向和 85 项相邻检查通过，Q16 九项图与成本对照一致。表达式实例、完整探索生命周期及第 1–6 项仍开放。

[固定 CTE 模式与成本证据](gporca_alignment_a6_cte_mode_evidence.md)实测直接转发、物化和混合三种固定根均承担同样的全量搬运及条件物化估计，直接转发连续三次工作表为零行。已明确候选、定价、准入与 Pipeline 构造共享模式合同的实施边界，第 3 项及其留出与峰值验证继续开放。

[CTE 固定物化合同](gporca_alignment_a6_cte_fixed_policy.md)已接通严格内存请求中的明确物化选择。producer 与消费者上下文、定价、准入和构造共同消费模式；扫描统计保留原生行数上界。73 项定向、完整 795 项中 794 通过，唯一失败仍为原 Q16 预算门。自适应细分、重复执行、实际峰值、留出和原门继续开放。

[聚合参数及 FILTER 的投影工作](gporca_alignment_a6_aggregate_projection_work.md)已接通原生槽位共享规则。实际重复定价反例转绿，32 项定向及 4 份默认原生 SQL 通过。完整 796 项中 795 通过，唯一失败仍为原 Q16 预算门。状态更新、合并、终结工作与校准继续开放。

[无分组聚合的 FILTER 求值共享](gporca_alignment_a6_aggregate_inline_filter_work.md)已验证。普通内联 FILTER 按实际选择槽位计价，DISTINCT 筛选仍保留独立阶段。32 项定向、4 项原生 SQL 通过，完整 796 项中 795 通过，唯一失败仍为原 Q16 预算门。九项图对照一致，减少 154 项可选和 16 项必需工作，原门及状态工作与成本校准继续开放。

[无分组聚合的状态工作定价](gporca_alignment_a6_ungrouped_aggregate_state_work.md)已接通所选回调路径、普通和 DISTINCT 重放更新、指针写入、合并及终结。两条真实 COUNT 路径的成本差异已验证。33 项定向及 4 项原生 SQL 通过，完整 797 项中 796 通过，原 Q16 预算门仍失败。有分组状态工作、函数校准、留出和原门继续开放。

[有分组聚合的状态工作定价](gporca_alignment_a6_grouped_aggregate_state_work.md)已将 grouping set 的普通及 DISTINCT 更新、输出组终结和完美哈希的稠密状态工作接入共用模型。33 项相邻、5 项完美哈希及 4 项原生 SQL 通过。完整 CBO 为 797 通过、1 个原预算失败、0 跳过。诊断的根计划形状、最终选择与搜索工作量保持，已逐条解释成本变化。动态合并、启动阶段核算、校准、留出和原验收门继续开放。

[固定选择的投影输入布局](gporca_alignment_a6_selected_projection_layout.md)已移除仅用于定价的计划片段复制。归并别名、LIMIT 透传、列次序与类型继续参与原生投影省略判定。122 项定向及相邻检查通过，完整 CBO 为 798 通过、1 个原预算失败、0 跳过。九项诊断对照一致，可选工作减少 15872，必需工作减少 3306。原验收门和其余只读接口迁移继续开放。

[回滚后排队的表达式任务](gporca_alignment_a6_queued_expression_identity.md)已按原始 Memo 成员身份校验探索、变换和实现任务。删除槽位抛异常与复用槽位误执行规则的反例均已通过。76 项定向及相邻检查通过，完整 CBO 为 798 通过、1 个原预算失败、0 跳过。九项诊断对照及搜索工作量一致。局部变换跨无关修订的重试、完整探索闭包和原验收门继续开放。

[跨 Memo 修订的局部变换任务](gporca_alignment_a6_queued_transform_dependencies.md)已在源组性质和孩子探索状态仍有效时继续执行原任务。全局规则和孩子变化的对照仍由组任务重验。77 项定向及相邻检查通过，完整 CBO 为 799 通过、1 个原预算失败、0 跳过。九项诊断对照一致，可选工作增加 66，必需工作增加 5。组级闭包和原验收门继续开放。

[扫描列统计采集与冻结快照](gporca_alignment_a6_shared_scan_statistics.md)让关系估计和 CBO 冻结元数据消费同次采集的原始列统计。47 项统计及相邻检查和 9 项带输入表函数检查通过，完整 CBO 为 801 通过、1 个原预算失败、0 跳过。九项诊断对照和工作量一致。只读扫描形状和原验收门继续开放。

[从冻结扫描布局派生统计](gporca_alignment_a6_readonly_scan_shape.md)直接读取叶扫描的过滤和输出布局，回调继续使用独立的绑定数据。51 项 CBO 定向及相邻检查、147 项默认优化器关系统计与过滤检查通过，完整 CBO 为 802 通过、1 个原预算失败、0 跳过。九项诊断对照一致，必需工作减少 14，可选工作保持。完整原生统计接口和原验收门继续开放。

[从冻结布局派生结构唯一性](gporca_alignment_a6_readonly_unique_sets.md)移除了读取键证明所需的计划复制与空孩子节点，验证了投影映射、归并别名及裁列后的证据。32 项 CBO 定向及 116 项相邻检查通过，完整 CBO 为 803 通过、1 个原预算失败、0 跳过。九项诊断对照和搜索工作量保持。

[按需派生子组唯一键](gporca_alignment_a6_demand_unique_sets.md)由本地算子决定何时向 Memo 取子键。分组聚合的表目录读取由 1 次降至 0 次，投影保持一次并继续得到正确的键。完整 CBO 为 804 通过、1 个原预算失败、0 跳过，九项诊断对照及搜索工作量一致。其他原生性质和完整第 1–6 项继续推进。

[从 Memo 布局派生列裁剪](gporca_alignment_a6_column_lifetime_layouts.md)已消除无变化候选的计划复制，并验证宽布局的预算停止边界。该版本的完整 CBO 为 806 通过、1 个原预算失败、0 跳过，九项诊断对照一致，可选工作为 494294。

[从派生布局构造列裁剪候选](gporca_alignment_a6_column_lifetime_candidates.md)移除了变更候选的整段树复制与重新捕获。九项诊断对照一致，可选工作降至 473070，减少 21224。完整 CBO 为 807 通过、1 个原预算失败、0 跳过。原预算门和第 1–6 项整体验收仍开放。

[Group 探索收尾复用已完成成员](gporca_alignment_a6_inflight_group_closure.md)验证了无关插入场景的孩子任务由 2 次减至 1 次，保留真实孩子变化和全局规则的重验。同步前完整 CBO 为 808 通过、1 个原预算失败、0 跳过。同步后 68 项定向通过，九项诊断对照和搜索工作量一致。

[Expression 探索跨无关修订收尾](gporca_alignment_a6_inflight_expression_closure.md)由原 Expression 任务核对局部变换的完成证明并发布状态，避免 Group 再次调度同一个孩子。68 项定向检查通过，完整 CBO 为 808 通过、1 个原预算失败、0 跳过。九项诊断对照一致，可选工作增加 1 个上下文检查单位。

[Group 在成员探索排空后跨无关修订收尾](gporca_alignment_a6_group_exploration_drain_completion.md)将无关插入场景的根 Group 任务从 3 次降为 2 次。87 项定向检查通过，Q16 九项完整搜索诊断对照一致；可选工作增加 13，原 300000 门在两种剪枝模式下仍失败。

[探索绑定历史按阶段隔离](gporca_alignment_a6_stage_binding_history.md)让初始变换与晚到绑定都按实际阶段读写历史。95 项定向及相邻检查通过，Q16 九项诊断对照一致，原预算门仍开放。

[归并后的输入根算子类型](gporca_alignment_a6_opaque_region_root_type.md)使 `BINDING_REGION` 在实际类型变化时补齐绑定和候选，同类型仍复用。86 项定向及相邻检查通过，Q16 九项诊断对照一致，原预算门仍开放。

[Expression 在变换排队前复用已探索孩子](gporca_alignment_a6_inflight_child_continuation.md)验证局部和全局父规则均可复用当前子组证明。69 项定向检查通过，完整 CBO 为 809 通过、1 个原预算失败、0 跳过。活跃候选与根计划一致，两处中间记录改用同一上下文中的同价候选。可选工作减少 677。

[全 Memo 探索恢复未完成的组调度](gporca_alignment_a6_all_exploration_resume.md)补齐局部停止后尚未排队的组，晚到时复用仍有效的组证明。71 项定向检查通过，完整 CBO 为 811 通过、1 个原预算失败、0 跳过。根搜索的九项诊断对照与工作量一致。

[关系过滤改写读取冻结的比较基准](gporca_alignment_a6_frozen_filter_observation.md)移除了绑定坐标保持时用于改写比对的额外表达式复制，保留列重排对照。82 项定向检查通过，完整 CBO 为 813 通过、1 个原预算失败、0 跳过。根搜索的九项诊断与工作计数一致。

[从冻结绑定判断过滤规则能否产生候选](gporca_alignment_a6_filter_region_promise.md)让可判定无改写机会的绑定在复制原生片段之前结束。复杂扫描回调和不可见子组的谓词仍由原生改写消费。

[扫描改写直接比较冻结过滤谓词](gporca_alignment_a6_frozen_scan_filter_observation.md)移除了构造片段后的第二份扫描过滤集合复制，并用固定扫描执行核对了谓词变化和文件信息变化两条候选路径。

[结构绑定键复用不透明子组依赖](gporca_alignment_a6_binding_filter_dependencies.md)在构造绑定身份时收集过滤性质的叶子输入。两侧叶子的新增等价表达式均能使已收尾的规则重开。完整诊断减少 2392 个上下文工作单位，九项对照一致。

[统计依赖复用结构绑定遍历](gporca_alignment_a6_binding_statistics_dependencies.md)从同一次绑定遍历收集统计依赖输入，保留原有的子组读取顺序和完成记录。完整诊断少 161 个上下文工作单位，九项对照一致。

[规则完成记录复用所属组版本](gporca_alignment_a6_application_local_revision.md)让只读取当前逻辑子树的应用跳过无关 Memo 变动后的逐组校验。相关子组变化或归并仍按原读集比较，外部统计和显式过滤输入继续使用完整读集。

[原生过滤规则声明直接子组性质依赖](gporca_alignment_a6_filter_child_properties.md)让过滤下推的规则应用和探索完成状态共用局部依赖。Q16 完整诊断减少 46953 个可选工作单位，两种原预算运行的逻辑部分已与完整诊断一致，物理搜索仍未完成。

[调度前复用已完成的子组探索](gporca_alignment_a6_explored_child_admission.md)让父任务直接读取仍有效的孩子完成状态。完整诊断减少 8190 个可选工作单位，两种原预算运行已走完物理实现并进入表达式优化。

[冻结算子持有孩子统计列依赖](gporca_alignment_a6_frozen_child_statistics_layout.md)让多个物理候选和优化请求共用标量读取及输出透传的列依赖。完整诊断减少 7092 个生成工作单位，九项对照一致；两种原预算运行均完成 48 个表达式优化任务。

[冻结算子共用标量性质分析](gporca_alignment_a6_frozen_scalar_properties.md)让孩子统计列、物理候选准备和 CTE 重排检查复用标量分析。完整诊断减少 5794 个生成工作单位，九项图和成本对照一致。

[片段复用冻结输出坐标](gporca_alignment_a6_q16_physical_work_attribution.md#片段复用冻结输出坐标)使 Q16 两种完整诊断各减少 14834 个片段构造工作单位，计划与成本一致。原 300000 预算下分别建立 136 和 140 个优化上下文，完成门仍开放。完整诊断中开启剪枝多消耗 4245 个单位，剪枝计数为零。

[普通 CTE 请求中的自适应与固定物化候选](gporca_alignment_a6_cte_policy_alternatives.md)已分别登记、定价并固定执行两种策略。57 项定向检查通过，完整 CBO 为 814 通过、1 个原预算失败、0 跳过。四种自适应运行形态的固定重放已覆盖缓冲路径，模式分价与实际峰值继续待验。

[外层 Pipeline 对自适应 CTE 模式的影响](gporca_alignment_a6_cte_outer_pipeline.md)已用同一固定根重放直接转发、缓冲、直接转发。三次结果一致，工作表均为零行。该对照确定了自适应分价所需的外层消费能力输入。

[CTE 初始计划覆盖固定物化策略](gporca_alignment_a6_cte_seed_policy.md)已验证普通请求可在零可选预算下得到支持批次索引的固定物化计划。46 项定向检查通过，完整 CBO 为 822 通过、1 个原 Q16 预算失败、0 跳过。

[分组哈希聚合的首批状态终结成本](gporca_alignment_a6_grouped_aggregate_startup.md)按原生输出向量拆分启动和总终结工作。58 项定向检查通过，完整 CBO 为 815 通过、1 个原预算失败、0 跳过。AVG 固定候选及原根搜索诊断对照一致。 串行普通哈希后来按第一个有输出的 grouping set 估算首批终结，固定候选和 14 项定向检查通过。

[普通哈希聚合的状态初始化成本](gporca_alignment_a6_hash_aggregate_initialize.md)按所选输出组估计基本初始化工作。实际执行的 grouping sets 回归覆盖四组状态，已验证启动及总 CPU 计价所用的初始化工作。多 driver、表周转、导入和分区合并仍待校验。

[普通哈希聚合的原生状态工作实测](gporca_alignment_a6_hash_aggregate_runtime_work.md)固定候选验证了串行、并行和强制导出的回调工作，并复现了周期键布局对基数采样的偏差。固定候选分别实测了原生与导入状态行的归并键查找及重复状态回调，确认了常规 row group 与向量级调度的差异。局部状态、导入和归并的生产计价仍待接入。

[所选分组键范围约束基数估计](gporca_alignment_a6_group_key_domain_cap.md)将原生键范围用于各 grouping set 的基数估计。固定聚簇输入从 4631 收紧到真实的 4096 组。提前停止的均匀输入估计及有序偏斜反例已测量，采样低估和偏斜校准继续开放。

前一Memo性质读取纪元见[Memo性质读取结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_memo_property_handle_v1/result.json)：完整CBO768通过/1个原Q16失败/0跳过，性质14项和原生37项通过。先前[固定统计复用身份结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_reused_statistics_identity_v1/result.json)保留其765/1及定向48项纪元；[统计生命周期结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_statistics_lifetime_v1/result.json)保留其47项及764/1纪元。原DISTINCT第431行、AVG第38行及失败后未执行语句继续开放。此前[组级逻辑性质结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_group_property_lifetime_v1/result.json)的独立14组串行失效模型、公共SQL默认/五配置保留原验证纪元，不改写为本次重跑；当前仍不属于全绿验收。

组级性质切片的[远程集成](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_group_property_lifetime_remote_integration_v1/result.json)无冲突：8项存储/测试源码变化未影响本切片输入及10个运行文件，六目标预演无构建工作，合并后5项定向通过；完整CBO与配置数字仍保留上述验证纪元。

前一局部函数统计切片的[远程存储并发集成](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_native_function_metadata_remote_integration_v1/result.json)无冲突：当时该切片输入及10个运行文件未变，六目标预演无构建工作，合并后5项定向通过；其完整CBO与配置数字保留对应纪元，不改写为当前切片重新执行。

既有条件内存排名修复已经恢复主样本共享收益，剩余留出与模式估价归 Task 8.3，见[CTE 准入](gporca_alignment_a6_cte_admission.md)；AVG 已进入实际定价，剩余工作量描述与校准归 Task 8.4，见[AVG 审计](gporca_alignment_a5_avg_sum_cost_audit.md)。已修复事项不重新列为待定位问题。全族范围见[源码库存与缺口](gporca_alignment_a5_family_audit.md)。

### A0：参考与对应表

- [x] 固定参考身份及 73 个实际读取文件的原始字节 SHA-256；见 [参考指纹](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a0_reference_v1.json)。不是上游版本证明；后续参考更新按差异重新登记。
- [x] 登记选定子 cost context、统计基线和子计划枚举的本地来源及保留范围；见 [A0 §1、§2](gporca_alignment_a0.md)。
- [x] 扩展迁移映射，增加类/方法职责、状态转换、调用顺序、所有权、适配例外和验证位置；见 [A0 §2–4](gporca_alignment_a0.md)。尚非实现等价证明。
- [x] 更新 `interface_contracts.md` 的目标合同，标明旧 API 的迁移地位；旧生产接口的实际迁移与删除见 A4 审计。
- [x] 分类当前未提交代码和材料；见 [A0 §5](gporca_alignment_a0.md)与工作区指纹。bounded statistics 保留至 A3，Catalog/事务改动独立，混合文件须按差异切片提交。

### A1–A3：建立一致的核心数据合同

- [x] 确定原生快照、匹配视图、输出槽和列绑定边界；补齐 Memo/snapshot 稳定拥有关系和 Job 生命周期合同，复用现有只读访问，见 A1 实施记录。可恢复 Binding、统一物理 Memo 和逻辑来源已完成对应 A2 切片；完整生命周期及 Job 接入已由 A4 验收。
- [x] 逻辑/物理描述进入统一 Memo；保留原生配方，完成组成员、合并/回滚、逻辑 epoch 失效和逻辑来源切片。完整生命周期已由实际 Job 驱动。
- [x] 接入 OptimizationContext/CostContext、固定子成本选择、阶段/版本身份及 Group 请求注册；required relational properties、相关/CTE 输入身份已纳入请求键。
- [x] 冻结完整原生统计，接入固定子快照的原生派生服务；对应合同测试与完整 CBO 回归见 A3.4a/b 实施记录。
- [x] 实际 CostContext 成对拥有 current/baseline 输出统计，接入首批原生定价与固定物理程序细化；缺少必要子 baseline 时拒绝，不回退代表统计。见 A3.4c。
- [x] 显式分解原生子统计需求，验证 raw/canonical 列坐标、完整统计对的执行/抽取门及低估计不授予硬内存准入；见 A3.4d。
- [x] 保持估计统计、baseline 和语义上界独立；低估计不授予聚合硬内存额度，固定配方前无可信下界不剪枝。A3.4d 的 tiny retention 硬额度拒绝及现有 unknown-memory/lower-bound 回归在当前完整 CBO 通过，见 A4 审计。
- [x] 首批路径的请求/派生/定价、取消与原子发布回归见 A3.4c/d；Group/Expression 状态与物理变换 Job 已在 A4 接入并验收。

### A4：第一条端到端路径

- [x] 以 Scan/Filter/Project/Join 与排序属性需求为首批范围，贯通逻辑变换、物理实现入 Memo、子请求、属性补齐、成本比较和固定计划执行。
- [x] 按参考 Job 的职责实现探索、实现、group 优化和 expression 优化状态转换；记录任务创建、等待、恢复、完成以及阶段结束轨迹。单线程执行不省略这些状态语义。
- [x] 验证新增表达式触发后续探索/优化、相同请求合并等待、环处理、搜索阶段、预算耗尽及取消。已经选中的子 cost context 不因其他候选更新而变化。
- [x] 从 root winner 沿选中的 child contexts 抽取，交给 `native_physical_plan_builder.*`；实际算法、方向和 enforcer 必须与定价记录一致。
- [x] 扩充 `test/optimizer/cbo_scheduler.cpp`、`cbo_search_engine.cpp` 和原生执行测试；通过仅关闭首批路径，不宣称全框架或全算子完成。

独立 review 及重要发现修复已按 [A4 实施计划](gporca_alignment_a4_plan.md)完成；最终 510/510 及逐项审计关闭本阶段。

### A5：后续框架对齐与算子迁移（进行中）

用户已授权完成 A5、A6，按 [A5/A6 实施计划](gporca_alignment_a5_a6_plan.md)逐切片推进。Task 1–5（A5.1–A5.3）已验收，A5.3 验收纪元完整 `[cbo]` 为 547/547、0 跳过，见 [A5.1 审计](gporca_alignment_a5_1c_audit.md)、[A5.2 审计](gporca_alignment_a5_2_audit.md)和 [A5.3 审计](gporca_alignment_a5_3_audit.md)。Task 6 / A5.4 已验收，当前按本节统一顺序推进 Task 8 根因修复及全族迁移，Projection/Filter/INNER Join 外部统计切片见[能力边界](gporca_alignment_a5_4_outer_statistics.md)、[Filter 说明](gporca_alignment_a5_4_filter_statistics.md)、[Join 说明](gporca_alignment_a5_4_join_statistics.md)、[固定 CTE 执行](gporca_alignment_a5_4_cte_execution.md)及[CTE 统计](gporca_alignment_a5_4_cte_statistics.md)及[CTE 提取](gporca_alignment_a5_4_cte_extraction.md)及[CTE 内部搜索](gporca_alignment_a5_4_cte_search.md)及[CTE 物理上下文](gporca_alignment_a5_4_cte_properties.md)及[CTE 重优化](gporca_alignment_a5_4_cte_reoptimization.md)；A5.5 已按[逐项审计](gporca_alignment_a5_5_audit.md)完成；全产品族迁移和 A6 仍未完成。

复核来源：2026-12-09 以 `72a991d1305` 的 CBO 实现为基线，核对当时 73 个冻结 GPORCA 参考文件指纹。这是当时的静态审查记录；A5.1–A5.3 的后续实现与运行证据以各自审计为准。本节继续跟踪未闭合事项，不重复开启已关闭的 R1–R7。

| 顺序/优先级 | 编号 | 待办 | 前置与作用范围 |
| --- | --- | --- | --- |
| 已完成 | A5.1 | 当前已接纳实现的固定子统计、计划统计与定价合同 | Task 1–3 及逐项审计已关闭，A5.1 验收纪元 CBO 527/527；不代替 S5 全产品域或 A6 |
| 已完成 | A5.2 | 规则 Promise、局部限额与正常截断结果发布 | Task 4 审计及其验收纪元完整 CBO 543/543；共享预算、原子候选和实际 Job 消费者已验证 |
| 已完成 | A5.3 | 显式子优化顺序及前序固定选择消费 | Task 5 审计及其验收纪元完整 CBO 547/547；原生 Hash Join 顺序、固定槽位、统计对、共享及取消已验证 |
| 已完成 | A5.4 | 相关统计、CTE producer/consumer、重扫/物化的实际流程 | A5.1、A5.3；能力未接通前继续明确拒绝，不伪造支持 |
| 已完成 | A5.5 | 搜索阶段的规则集合、局部额度、成本目标与时间停止 | Task 7 逐项审计通过，其验收纪元 CBO 612/612；不代替 A5.4 或 A6 |
| 待办 | A5.6 | [表达式与子计划共享](gporca_alignment_a5_6_expression_sharing.md) | Task 8，按 E1–E8 验收，复用 A5.1–A5.5 及原生算子合同 |

#### A5.1：固定子统计与实际定价（已验收）

Task 1–3 已按[逐项审计](gporca_alignment_a5_1c_audit.md)关闭：当前 26 个原生工厂、ORDER enforcer 和 3 个固定语句包装的统计/定价合同已核对。A5.1 验收纪元的稳定 `[cbo]` 为 **527/527、0 跳过**，包含匹配的 C++ 和 CBO SQL 用例；不替代 S5 完整产品域迁移或 A6 默认/配置、完整 SQL、资源和性能验收。

- [x] 固定子选择后派生完整 current/baseline，再准备原生函数、排序/物化/状态描述并定价；成本和配方消费该选择，不读代表组的冻结行数。
- [x] 行数、分组、宽度及内存估计进入父算子；原生点估计、成本下限、计划整数 hint 和语义上界保持分离，低估计不新授予硬内存准入。
- [x] 检查子选择前的拒绝与定价后的下界剪枝；修复统计相关聚合资格和排序 wrapper 顺序，保留原生结构/能力及完整统计对相同条件下的有效剪枝。受控空间与完整门证明对应范围。
- [x] 固定图执行、完整统计对原子发布、异常/取消及恢复检查通过；删除旧 `FinalizeSelectedRows`、过早资格准备及 Hash/Perfect 的重复排序绑定。

| 已完成任务 | 交付与证据 |
| --- | --- |
| Task 1：一元算子 | LIMIT/TopN/UNNEST 固定输入精度，见[记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_unary_cost_v1/result.json) |
| Task 2：聚合与 SetOp | 四种聚合、六种集合操作的完整统计、原生准备、受控组合、未知统计及实际 spill/取消；见[审计](gporca_alignment_a5_1b_audit.md) |
| Task 3：全当前实现审计 | Window、TopKey、Sample、UNNEST 来源、聚合资格/排序准备、其余通用实现和语句包装；见[审计](gporca_alignment_a5_1c_audit.md)及[最终证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_task3_closure_v1/result.json) |

最终完整门首轮发现有序 list 的分区配方构造失败；公共准备顺序修复后重新冻结验证为 527/527。失败日志、原生回调及有序 wrapper RED→GREEN、每批验证范围和旧路径退出均保留在上述证据中。下一项为 A5.2。

#### A5.2：规则 Promise、局部限额与有效进展（已验收）

Task 4 已按[逐项审计](gporca_alignment_a5_2_audit.md)关闭；[最终证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_2_task4_closure_v1/result.json)绑定当前源码与运行身份，完整 CBO 为 **543/543、0 跳过**。参考 `CGroupExpression::Transform` 的绑定前 Promise/绑定限额和 `CJobTransformation` 的正常结果发布，保留原生服务与单一查询预算。

- [x] 表达式 Promise 在绑定枚举前执行，具体合法性和生成仍由原生规则承担；冻结规则/策略绑定与工作额度生效。
- [x] 区分正常局部停止、全局耗尽、异常和取消；保留完整候选、允许后续规则/实现/定价推进，不记忆未完成绑定，不发布半个计划。
- [x] 完成递增 Join、多备选绑定、独立小空间穷举与固定物理根执行；发布仍消费同一查询总预算，局部停止也验证 Memo 不变性。
- [x] 核对实际探索/实现 Job、冻结配置与共享预算消费者，删除无用分类和旧接口/根缓冲。必要物理工厂继续作为原生适配；阶段实际规则/工厂集合选择仍由 A5.5 完成。

#### A5.3：子优化顺序与前序选择（已验收）

[ExpressionOptimizationJob](../../src/optimizer/cbo/search_engine.cpp)与 seed 已接入显式子优化排列，子请求接收按物理槽位保存的已选前序属性和统计对；框架切片 [90 项定向及相邻检查](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_3_child_order_v1/result.json)通过。原生 Hash Join 现声明右孩子优先，真实 Seed/Job 请求和固定执行的[后续 94 项检查](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_3_native_order_v1/result.json)通过，手动请求消费者已迁移到完整物理槽向量。反向 current/baseline 精确快照依赖、共享请求等待/恢复及 Seed/可选 Job 取消已补齐，最终完整 `[cbo]` **547/547、0 跳过**，见 [A5.3 审计](gporca_alignment_a5_3_audit.md)。普通 Join 不因此宣称已有相关统计服务。参考 `CPhysical::Eceo`、`UlFirstOptimizedChildIndex` 和 `ComputeChildReqdProps`，分别建模优化顺序与最终物理孩子位置。

- [x] 为候选建立显式、可验证的子优化顺序，seed 与可选 Job 共用同一合同；支持前序派生属性和 current/baseline 统计影响后续请求。
- [x] 优化次序改变不改变 CostContext.children/抽取的物理位置；固定前缀变化时重算后缀请求与统计，不改写已冻结子选择。
- [x] 覆盖左右两种顺序、前序选择改变后续请求、共享子请求等待/恢复，以及取消/预算边界；在相关/依赖型 Join、CTE 接纳前验证此合同。

#### A5.4：相关输入、CTE 与重扫/物化

Task 6 / A5.4 已按[逐项合同审计](gporca_alignment_a5_4_audit.md)关闭。[原生源能力对照与修复](gporca_alignment_a5_4_cte_source_requirements.md)补齐零预算 producer 备选；最终定向 3、完整 CBO 622/622，0 跳过。以下切片段落保留当时范围，当前状态以本行及逐项审计为准；Task 8–10 与完整 A5/A6 仍开放。

outer/CTE 统计身份已进入请求键，Projection/Filter/INNER Join 外部统计、CTE 固定构造执行、选定人口统计、最终提取及内部原生搜索已有切片证据。
[选定物理上下文](gporca_alignment_a5_4_cte_properties.md)现区分相同人口下的不同 producer 方案，并将经过验证的排序/源属性映射到 consumer。
[顺序回推与重优化 Job](gporca_alignment_a5_4_cte_reoptimization.md)已验证 producer 重新优化、query 新上下文和实际依赖等待/恢复；
[选定构造参数](gporca_alignment_a5_4_cte_parameters.md)已贯穿配方/提取/原生构造，校验配置/schema/策略与已知源声明，并验证三种模式的重复固定执行；
[基础生命周期](gporca_alignment_a5_4_cte_lifecycle.md)已验证实际中断/异常、单线程提前关闭与同图恢复。
[条件物化与准入](gporca_alignment_a5_4_cte_admission.md)已区分必需峰值与条件估计，修复流式路径的硬额度误拒绝，保留运行时准入与严格已知请求拒绝；
[运行时资源与模式切换](gporca_alignment_a5_4_cte_runtime_memory.md)已验证真实 OOM 后同图恢复及随预算重选模式，修复切回流式时旧物化集合残留。[非递归 CTE 客户端入口](gporca_alignment_a5_4_cte_client.md)已接通，验证共享/嵌套求值次数、参数及目录重绑定，非法作用域/布局与递归继续拒绝；该入口切片完整 CBO 589/589 通过。[独立 consumer 属性](gporca_alignment_a5_4_cte_independent_properties.md)已验证兼容排序直接继承、不兼容排序独立 Sort、native batch 声明及 rescan/replay/mark_restore 明确拒绝；修复 CTE scan 派生覆盖 Sort 交付属性的问题，定向 2 项及相邻 148 项通过。[未知源基数](gporca_alignment_a5_4_cte_unknown_statistics.md)已验证三模式 × 两预算 × 两线程的统计未知标记、严格已知内存拒绝及 48 次实际执行/最终释放，CTE 联动 37 项通过。其余完整属性组合、重扫物化 owner、其他未知列域及相关形态，以及阻塞/并发关闭等其余生命周期范围仍未完成；原生自适应模式的精确定价与性能校准继续归 A6。
[固定图空人口](gporca_alignment_a5_4_cte_empty_population.md)已补空→2051 行→再空的重复执行：24 图共 144 次固定根和 24 次正常客户端查询，验证三模式、已知/未知统计、两预算/线程、完整结果与最终 owner 释放；定向 1 项及既有 CTE 联动 37 项通过、0 跳过，无生产修改。该边界不关闭 Task 6，也不重新开启已验收的 A5.5。 合并通用 profiler 布局更新后，86 个目标重新构建并完成[613/613 集成验证](gporca_alignment_a5_4_cte_empty_integration.md)，0 跳过。
[Aggregate 外部统计](gporca_alignment_a5_4_outer_aggregate_statistics.md)已接入原生分组、grouping sets 与无分组 first 的选定孩子派生，验证深度 1/2、NULL/空输入及独立 current/baseline；两项测试含 40 个组合，定向和相邻统计/定价门共 163 项通过、0 跳过（计数重叠）。这是统计服务与 CostContext 合同，不新增相关 SQL 准入或物理执行证明；非 INNER 外部 Join、原生重扫/物化与其余 Task 6 边界仍开放。
[SEMI/ANTI 外部统计](gporca_alignment_a5_4_outer_semi_statistics.md)已覆盖左右保留侧，直接复用完整原生 Join 域覆盖及空匹配侧语义；16 个控制组合验证实际双孩子 CostContext 的 current/baseline，定向与相邻共 206 项通过、0 跳过（计数重叠）。不套用 INNER 后置 Filter，不新增 SQL 准入或物理执行证明。LEFT/RIGHT/OUTER/MARK/SINGLE 外部条件及其余 Task 6 边界仍开放。
[Outer/MARK/SINGLE 外部统计](gporca_alignment_a5_4_outer_preserved_statistics.md)已接入其完整原生 Join 服务，40 组合验证深度、双侧空输入、NULL 扩展、输出类型及 CostContext 统计对；定向 4 项、相邻 207 项通过、0 跳过（计数重叠）。普通比较 Join 的十种类型现有统计服务，额外表达式/duplicate-elimination 特殊形态继续拒绝；原生保守估计不冒充精细参数选择率或新增 SQL 准入。Task 6 其余形态与生命周期边界继续审计。

[CTE 外部线程中断](gporca_alignment_a5_4_cte_external_interrupt.md)已补三模式 × 线程 1/2 的等待中 producer 取消及同图恢复，共 12 次取消、12 次完整恢复；核对原生错误、实际活跃源、完整结果和最终 buffer 基线。新增一项及既有 CTE 联动 38 项通过、0 跳过，无生产修改或功能 RED；不宣称所有 I/O/阻塞事件或并发 Fetch/Close 已覆盖。

[默认相关 SQL 客户端](gporca_alignment_a5_4_correlated_client.md)现已通过完整 Planner、实际 CBO 搜索与正常预备图执行：LATERAL、EXISTS/NOT EXISTS、标量 SUM/COUNT × 两预算，共 30 次完整执行。修复纯键 MARK 元数据误拒绝及 COUNT 单行右侧准备缺口，不放宽 raw depth/额外状态能力门；定向 3 项、相邻 29 项及完整当前 CBO **621/621、0 跳过**通过，计数重叠。Task 6 尚待逐项关闭审计，Task 8–10 与 A5/A6 整体继续开放。

参考 `CStatsContext` 的统计对传播，以及 `FScheduleCTEOptimization` 与 `PrppCTEProducer` 的要求映射、重优化及等待流程。

- [x] 接入实际相关输入的 current/baseline 原生派生服务，验证深度、绑定、参数和发生身份，不以 canonical group 统计代替必要输入。
- [x] 建立 CTE producer/consumer 请求、统计、要求回推、重优化及等待/恢复流程，验证共享 producer 与不同 consumer 要求的正确性。
- [x] 按 DuckDB 原生执行能力接通重扫/物化的属性请求、构造、成本与内存所有权；可以复用算子内部已有物化，不强制复制 ORCA 物理节点布局。
- [x] 覆盖重用、取消、关闭和资源拒绝；未具备原生执行能力的分布式或 mark/restore 等请求继续明确拒绝。

#### A5.5：阶段持有实际搜索策略（已验收）

Task 7 已按[逐项审计](gporca_alignment_a5_5_audit.md)关闭：阶段冻结实际规则、共享工作额度、成本目标和原生经过时间，产品入口先取得完整方案再开放探索；各阶段结果、当前版本 winner、正常停止与失败生命周期均已核对。
最新完整 CBO **612/612、0 跳过**，159 源码/测试、7 运行、21 参考身份匹配。具体演进见[规则](gporca_alignment_a5_5_stage_rules.md)、[额度](gporca_alignment_a5_5_stage_budget.md)、[产品入口](gporca_alignment_a5_5_product_stages.md)、[成本目标](gporca_alignment_a5_5_cost_threshold.md)及[时间限制](gporca_alignment_a5_5_stage_time.md)。

- [x] 阶段持有冻结的规则集合、局部工作额度与结束条件，探索/实现 Job 实际消费策略；实现能力不能因阶段配置缺失而被静默遗漏。
- [x] 支持先取得廉价完整方案、再开放昂贵变换，保留各阶段结果和有效 incumbent；阶段切换不重置查询总预算，不复用失效 context/统计/配方。
- [x] 用真实不同策略验证阶段改变搜索内容及停止时机，覆盖策略快照、切换、预算、取消和旧阶段 winner 失效；不用只更换编号或运行中修改回调代替。

#### A5.6：重复与等价表达式、公共子计划共享（待办）

- [ ] 按[实施方案](gporca_alignment_a5_6_expression_sharing.md)逐项验收 E1–E8。区分 Memo 匹配、运行时计算共享与物化收益，单独验证原方案、共享方案和正常选中方案。A5 负责局部交付，A6 复核全局影响。

#### 按族迁移与同步清理

- [ ] 先迁通用 Join、Aggregate、Order/TopN，再按已有覆盖清单迁 SetOp、Window、Sample、TopKey；每族消费其所需 A5.1–A5.5 合同，保留绑定、求值、恢复与资源拒绝测试，已有迁移资产继续复用。
- [ ] 各族替代实现验证后，同步删除过渡适配、失效接口及构建引用；A4 的旧核心控制路径保持已删除状态，不把清理统一拖到 A7。

本轮不新增机械对齐任务：RAII/原生容器、单线程调度、CostContext 的具体容器位置及原生 provider 工厂布局可以保留。必要对齐依据是职责、数据依赖、控制流程和有界进展，而非同名类或存储位置。

### A6：完整验收与成本校准（待办）

- [x] [受控搜索联合验收](gporca_alignment_a6_late_binding_barrier_resume.md#受控搜索联合验收2026-12-23)。使用受控成本的小候选空间对照参考流程和穷举结果，统一验证 A5.1–A5.6 的候选覆盖、顺序/统计传播、阶段策略、属性满足及剪枝安全；不要求不同成本模型下任意查询的物理计划完全相同。
- [ ] 复验完整 CBO、默认路径、配置及既定产品门；成本校准使用原生固定候选的实际执行数据，不能以框架结构对齐代替性能验收。

### A7：来源、平台与依赖收尾（待办）

- [ ] 每批实际迁入同步登记来源、修改和适用版权声明，验证 DuckDB C++17 构建与依赖闭包；完成目标平台检查后再关闭对应产品门。
- [ ] 核对各迁移切片的旧代码/接口退出项与产品状态；相关检查随切片推进，最终关闭依赖 A5、A6，不自动触发默认切换。

## 4. 实施与证据纪律

先完成 A0，再把 A1–A4 拆成可评审的贯通切片，不先堆积一整套无可执行验证的类骨架。每个完成且验证通过的切片及时提交并 push；英文提交说明明确范围。开始实施前细化对应接口与失败测试，不在此评估清单中臆定全部方法签名或工期。

2026-12-08 用户补充的长期执行要求，适用于后续 A0–A4 及专项增量：

1. **沿用现有代码风格。** 遵循仓库 [AGENTS.md](../../AGENTS.md) 及相邻 DuckDB 代码的命名、缩进、类布局、所有权和异常处理惯例；对齐 GPORCA 框架语义和流程，不照搬其代码风格。提交前完成适用的格式检查。
2. **按可独立 review 的切片提交。** 每个切片完成并通过相应验证后及时 commit、push，不把已完成改动长期留在本地，也不等 A0–A4 全部完成后才推送。提交说明用英文，准确限定该切片范围。
3. **让远程 review 可持续进行。** push 后同步提交号、变更范围、验证结果及尚未验证的边界，便于用户及时 review 远程代码；不把局部通过描述为整个阶段完成。
4. **保持提交边界。** 仅纳入当前切片的改动和必要文档/证据，保留其他未提交工作，不混入无关修改；若 push 失败，明确记录并解决，不将本地 commit 当成已经推送。
5. **及时移除废弃和过时代码。** 替代实现通过对应验证后，在相应切片或明确的后续清理切片中删除已废弃实现、旧接口、失效开关和无用的构建引用，不保留大段注释旧代码，也不长期并存两套生产流程干扰阅读和 review。确需临时保留的兼容入口须写明用途、退出条件及所属工作包，条件满足后立即移除，不把所有清理一律拖到 A7。旧实现的追溯交给 Git 历史；仍有效的语义回归和历史验收证据按其用途保留，不能以清理为由删除尚未解决的失败或必要测试。

用户已在清单评估后授权推进 A0–A4，取代此前“仅更新文档”的限制。既有 P0–P4 产品待办不删除，沿新架构重新接入验收；P5 默认切换不在当前范围，`debug_enable_cbo=false` 保持。既有构建/温控要求见 [专项约束](hardware_safety.md)，执行时同时遵守会话中更新、更严格的限制。

## 5. 历史切片纪元

以下保留各切片原始状态和链接，只用于追溯；其中通过数、待完成组合和“下一步”不覆盖第 3 节的当前状态与执行顺序。

> [未变输入坐标与同组映射](gporca_alignment_a6_input_coordinates.md)减少66416生成工作，完整打印候选/成本图逐字一致；完整CBO为 **ran tests: 749 passed, 1 failed, 0 skipped in 186s**。Q16原预算、原计划门及完整A5/A6仍开放，下一优先核对组/表达式局部变化与派生属性生命周期。


> [Join输出统计与片段坐标适配](gporca_alignment_a5_join_output_metadata.md)已提交验证范围：Comparison Join元数据桥接纳入本批，片段适配减少62601工作且打印候选/成本图保持。完整CBO状态为 **ran tests: 748 passed, 1 failed, 0 skipped in 203s**；Q16原预算及完整A5/A6继续开放。


> [规则完成检查前移](gporca_alignment_a6_dispatch_precheck.md)已独立验证：精确读集检查先于变换Job创建，列生命周期使用静态根适用性，动态Promise/局部额度路径保留。含待完成Join统计的闭包792654→758336，原预算及完整A5/A6仍开放。


> [只读过滤片段生命周期](gporca_alignment_a6_property_fragment_lifetime.md)已独立验收：跨Memo版本复用冻结读取片段，保留实际孩子类型/collation校验、事实失效及通用候选版本保护。含待完成Join统计的诊断减少58627工作；该组合Q16严格预算和完整Task8–10/A5/A6仍开放。


> [布局规则完成与根匹配复用](gporca_alignment_a6_exploration_reuse.md)已独立验收：精确完成读集扩展到不可变布局规则，根分派按类型/孩子数量及阶段掩码复用，保留局部额度路径。含待完成Join统计的完整闭包节省206142工作，但该组合Q16严格预算及完整Task8–10/A5/A6仍开放。


> [精确过滤依赖子图复用](gporca_alignment_a6_filter_dependency_dag.md)已独立验收：完整依赖身份按子图复用，保留别名与完整逻辑替代。含待完成 Join 元数据的诊断节省51189工作，但该组合的Q16预算回归仍开放；完整Task8–10/A5/A6未关闭。


> [DISTINCT 回灌读取成本](gporca_alignment_a6_distinct_replay_reads.md)已补齐：按原生聚合/grouping-set source 布局记录内部读取，复用既有类型宽度与选定统计；完整 CBO 和默认/配置证据见该页。CPU/峰值校准、其余 Task8–10 与 A5/A6 仍开放。


> [绑定完成依赖与原生过滤准备](gporca_alignment_a6_binding_checkpoints.md)已通过正式原预算、暂停恢复、JOIN性质及阶段回归；完整CBO与默认/配置、原生过滤影响面证据见该页。原DISTINCT/AVG、完整Task8–10与A5/A6仍开放。


> [绑定完成依赖与预算诊断](gporca_alignment_a6_binding_repeat_diagnosis.md)已找到受控原型的原预算完成路径：两种剪枝290208/291342工作，固定根各执行两次正确。生产实现与局部额度/取消控制仍待完成，原产品门及完整A5/A6保持开放。


> [原生过滤性质只读片段复用](gporca_alignment_a6_filter_property_fragments.md)已验证：同版本内复用原始 group/表达式片段，版本改变即清空；独立性质/别名/重试控制、公共 SQL 默认/五配置及完整 CBO 通过。待完成过滤准备的严格预算门、原 DISTINCT/AVG 与完整 A5/A6 仍开放。


> [等待中的探索 Job 生命周期](gporca_alignment_a6_inactive_expression.md)已补齐：Memo 版本变化后不再为退出活动成员的表达式重建变换任务。独立定向、公共 SQL 默认/五配置和完整 CBO 通过；待完成过滤准备组合、原 DISTINCT/AVG 与完整 A5/A6 仍开放。


> [Memo 同余重建与活动成员去重](gporca_alignment_a6_memo_congruence.md)已补齐：保留原表达式 ID、代表及输出槽映射，移除合并后的重复活动成员。独立验收 18 项控制、六份 SQL 默认/五配置及完整 CBO 通过；完整 A5/A6 与原 DISTINCT/AVG 门继续开放。


> [范围分区绑定与原生追踪边界](gporca_alignment_a6_partition_binding.md)已对齐：匹配器与原生服务共享输入链谓词，避免先展开原生不支持的区域。原Q16严格300000预算门在两种剪枝模式下通过，当前诊断用量269658/270452；完整CBO **725通过、0失败、0跳过**。原DISTINCT第431行、AVG第38行及完整Task8–10/A5/A6继续开放。


> [原生投影省略与固定子计划计价](gporca_alignment_a6_projection_omission_cost.md)已修复：定价与物理工厂共用原生省略条件，消费选定孩子的实际列布局；换序、重复列、常量、计算及 collation 控制保持。首纪元65项控制、公共SQL默认/五配置及24项默认聚合通过；最终纪元8项控制通过，完整CBO **723 passed, 1 failed, 0 skipped in 187s**。过滤 DISTINCT 原计划门恢复通过，原CBO DISTINCT为 **22通过/1失败**；原第431行、AVG第38行、Q16及完整A5/A6继续开放。


> [Memo 输入性质与局部过滤检查点](gporca_alignment_a6_filter_memo_locality.md)已实现局部绑定、有限等价别名与较早驻留组复用，修复重复投影拆分及阶段种子成本回退。27项原生过滤、53项相邻控制、公共SQL默认/五配置及额外原生SQL通过；完整CBO **721通过/1个已知Q16失败、0跳过**。原CBO DISTINCT现为 **21通过/2失败**，新增过滤计划误排名已定位到被原生构造省略的恒等投影仍计价，优先继续修复；AVG、全族迁移及A5/A6仍开放。


> [原生过滤输入性质接口](gporca_alignment_a6_filter_input_properties.md)已验证：同步保证谓词/volatile 回调、子工作器继承和异常作用域恢复，复用同一原生有界推导服务。26项原生过滤、34项相邻控制及五份SQL默认/五配置通过；完整CBO **711通过/1失败、0跳过**，Q16和原DISTINCT/AVG门仍红。该接口切片纪元的生产规则仍使用完整FilterRegion；后续接入见上方局部过滤检查点。


> [不透明输入语义边界](gporca_alignment_a6_opaque_input.md)已移除片段中的假空表载体，布局输入不能伪造零基数或成为物理计划。八种SQL形态16次导出执行、33项控制及五份SQL的默认/五配置通过；切片纪元完整CBO **710通过/1失败、0跳过**，Q16搜索完成门及原DISTINCT/AVG计划门继续保留。关系过滤的局部依赖和原生性质输入仍待完成，不据此关闭Task8–10或A5/A6。


> [列生命周期局部变换](gporca_alignment_a6_column_locality.md)已通过23项定向/相邻控制，五份SQL的默认及五配置检查；切片纪元完整CBO **708通过/1失败、0跳过**，Q16搜索完成门仍失败；后续远程集成重建及23项控制见同页记录。原生列分析器不变，父层保留Filter/Join投影，独立子树由子Job探索；固定物理图证明volatile输入求值屏障保持。下一步继续原生过滤下推边界及候选准备工作，原计划/成本门、全族迁移与A6整体仍开放。


> [冻结扫描、规则完成记录与绑定别名切片](gporca_alignment_a6_scan_search_progress.md)已补四处真实缺口；18项底层及相邻控制、三份公共SQL的默认/三配置检查通过。完整CBO **705通过/1失败、0跳过**：原有702项及三个新底层测试通过，新增Q16完整搜索门仍红，原Q16第431行和AVG第38行计划门也保留。优先评估完整FilterRegion绑定乘积与原生全片段遍历的控制流程，保持原合法候选域，再继续原定成本校准、全族/规则/入口及A6验收；完整A5/A6未关闭。

> [分组输出统计与压缩子组边界切片](gporca_alignment_a5_group_metadata.md)已通过 25 项定向合同、完整 CBO 696/696（0 跳过）及两份公共 SQL 的三配置检查。过滤 DISTINCT 原文件整份通过；原 DISTINCT 当前 22 通过/1 个共享输入计划失败，AVG 盈利性、全族/规则/A6 继续开放。

### 同版小语料预警

2026-12-22，#9 阻断调查。Linux RelWithDebInfo，103cf6bd7f5 工作区含并行开发改动，
shell SHA256 `6de7d951e5752b54d73014f586f6ed8493d01701427d1983b8099399838c8fac`。
此次只比较同一二进制的开关差异，独立提交树和完整产品门仍待验。

沿用 [S0](baseline/protocol.md) 的 fixture、11 条 SQL、设置和独立结果校验。
每例独立进程，A/B 为 debug_enable_cbo 关/开，预算默认 300000。
两个窗口各按 ABBA 预热一轮、测七轮。每侧合并 28 次取中位数，A 的窗口间中位差和窗口内 MAD 取最大作为噪声。
[逐次数据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_s0_paired.csv) 中计时换算为 ns，空字段表示缺失。
ClientContext 在绑定后分流，原生依次合计 planner、optimizer、physical_planner，
CBO 在 physical_planner 内搜索，只合计 planner 与 physical_planner，独立 optimizer 总时间未采集。
q10 两侧均有原生优化计时，不能据此证明 CBO 覆盖。首次 q01 读取缺失字段失败，未混入正式数据。

| SQL | 规划 ms A → B | 查询 ms A → B | 另起进程关闭 profiler 的 CLI ms A → B |
| --- | ---: | ---: | ---: |
| q02 过滤 | 0.35 → 3.15 | 1.02 → 3.88 | 1 → 5 |
| q03 三表连接 | 0.74 → 126.69 | 2.39 → 128.85 | 2 → 126.5 |
| q04 聚合 | 0.58 → 40.01 | 2.72 → 41.71 | 3 → 41 |
| q05 小范围连接 | 0.31 → 3.47 | 0.80 → 4.00 | 1 → 5.5 |
| q06 区间连接 | 0.35 → 2.84 | 1.38 → 3.95 | 1 → 4 |
| q07 TopN | 0.20 → 2.23 | 1.17 → 3.56 | 1 → 4 |
| q08 CTE | 0.69 → 11.33 | 1.73 → 12.39 | 2 → 12 |
| q11 连接控制 | 0.64 → 54.32 | 2.44 → 56.09 | 2 → 56 |

表内八例规划和查询均越门，q01、q09、q10 未越门。q03 与 q04 的 buffer 峰值中位数分别增加
5232024 和 2650664 字节，需验证来源。未测 RSS。两批分别通过 704 和 512 组结果。
第二批只复核越门项，CLI real 分辨率 1 ms，与 profile 按窗口槽位对应，来自不同执行。
第二批采样子进程返回 0 后外层脚本语法错误，已从原始输出独立核对全部结果、448 个计时及开关顺序。
CLI 仅复核量级，不能当作纯执行时间。

优先对 q03、q11、q04 核对搜索预算、候选规模及公共耗时，保留执行和资源对照。
q11 禁用连接顺序与方向后仍越门，单独限制连接枚举不足以解释全部差异。无新热点证据不重开复制优化。

### 分组连接的最终定价

同版 q03 的首个物理计划已可执行。原默认搜索用满 300000，产生 215 个连接候选，
却只有 8 个上下文。早期阶段成本约 2006370，后续 Memo 变更后只能返回成本约 2206290 的初始方案。
阶段间的成本受统计版本影响，不能直接复用旧胜者。

- 调试日志中 q03 的连接图与过滤下推分别调用 189、334 次。单独停用压缩仍耗尽预算。
  临时禁止连接枚举直接重入，或按原生裁列逻辑消除重复条件，都没有解除耗尽，未保留这两项修改。
- 复用 `SearchStage`、`OptimizeStages` 和已有分组 MARK 的定价阶段。仅默认策略下、连接重排可用、
  分组聚合直接消费相邻 INNER 比较连接时，完整规则阶段最多使用剩余总额度的八分之一，
  随后在当前 Memo 禁止新变换并重新定价。保持统一总预算、初始可执行方案、显式阶段和原有 MARK 策略。
  不按 SQL、表名或数据特征分派。H=1 仅改变规划搜索阶段，无新增执行或交换路径，H>1 未验证。
- 显式阶段对照中，q03 半额探索后最终定价消耗 64775，合计 215859，成本约 1408590。
  半额实测规划 127.17 ms，未改善。八分之一合计 80521，取得相同成本，选择此档。
  q04 直接套用半额后从 60386 增至 101878，故双表不套用。q11 禁用连接重排，保留原路径。

[同协议复测](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_grouped_join_pricing.csv) 的 shell SHA256 为
`d5b2ecee0b05d91a4e4890c61c52c993bdb71b9c7c50a8544246ae1af70a7dea`。
两批共 384 组结果通过。分组连接定价、产品阶段、连接图穷举与聚合复用定向共 6 通过、0 跳过。
新例在有无剪枝时均要求最终阶段完成、累计工作量符合预算且选胜优于初始计划，逐行核对固定计划输出。

| 查询 | CBO 规划 ms 修改前 → 后 | CBO 查询 ms 修改前 → 后 | 无 profiler CLI ms 修改前 → 后 | buffer 峰值字节修改前 → 后 |
| --- | ---: | ---: | ---: | ---: |
| q03 | 126.69 → 66.66 | 128.85 → 68.40 | 126.5 → 70 | 14724432 → 9532296 |
| q04 | 40.01 → 39.45 | 41.71 → 41.12 | 41 → 43 | 7926856 → 7926856 |
| q11 | 54.32 → 55.26 | 56.09 → 57.09 | 56 → 57.5 | 9492408 → 9492408 |

q03 的 buffer 预警解除，同版原生规划 0.73 ms、查询 2.33 ms，时间差仍阻断。q04 资源预警保留。
提前结束探索存在漏选风险，不代表完整枚举。停止继续调份额。后续优先核对压缩变换与其它规则组合的
实际收益、重复定价及未参与最终竞争的工作，保留完整候选参照和留出查询。

### 同一优化上下文内复用逻辑统计

#9 对照以 `51e30c60da5` 为基线。q04 的 ORDER、聚合及连接压缩分别产生 1、9、8 个根，
涉及 349 个可执行成本记录（含中间节点），都没进入最终树。压缩全部关闭时可选工作从
60386 降到 13572，但不能据此排除可能胜出的候选。临时合并只差输出编号的压缩投影使
别名维护增加，q04 工作反升到 74642，已放弃。保留原有 Memo 等价边界和全部压缩规则。

复用 [种子统计校验](gporca_alignment_a5_6_cse_planning_work.md#同一优化上下文复用种子的逻辑统计)。
种子未命中时，按上下文、逻辑表达式、各孩子当前及基线统计哈希查找同一搜索中的候选。
哈希仅作定位，逐位置核对组、快照对象与统计归属，再核对规范组快照及传递依赖。
物理统计修正、强制属性算子不参与。每个实现独立终结、定价和竞争。
调度可能在终结和发布之间切换，实现终结后即登记弱引用，不延长废弃计划生命周期。
每个哈希只保留最近一个来源，条目数受已有 100000 成本上下文上限约束，重置上下文时清空。

[40 组工作量对照](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_logical_statistics.csv)由同一检查入口分别链接基线
搜索实现和当前库，比较工作量而非链接模式间耗时。q3、q4、q11 使用 S0 关系和查询，
wide 为 dim 与 fact 按 id=k 连接并返回 fact 的 id、k、v 和 dim.region。
variant 0 为默认，1–3 分别只保留排序、聚合、连接压缩，4 关闭三者，其它规则与预算保留。
压缩列为逻辑表达式数/可执行成本记录数/胜者树节点数，stages 为各阶段工作/成本。
开关剪枝下各项候选计数、组数、上下文数、可选工作量、各阶段和最终成本均一致。
默认剪枝下必需工作量 q03 从 106683 降到 56604，q04 从 43372 降到 35472，
q11 从 57285 降到 43927，留出连接从 7014 降到 6587。

新增同输入双实现对照，种子物理修正后，旧实现的两个正式候选各建一对快照，
现在共享未经修正的 10、100 行快照。同步修复三个阶段测试对旧注册表长度的假设，
保留完整掩码、未知编号和跨阶段恢复断言。定向 48 项和 Q16、统计相邻 8 项通过，均无跳过。

[同协议逐次数据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_logical_statistics_paired.csv)，shell SHA256
`c50d05c622822b7590c3a0d0c3e41dc5320c9cbbe1d9a011636cc9d9d35c08cc`，两批 384 组结果通过。
相对上一批，q03、q04、q11 的 CBO 规划中位数分别从 66.66、39.45、55.26 ms
降至 48.59、36.69、47.60 ms，无 profiler 的 CLI 中位数从 70、43、57.5 ms 降至 51、38、50 ms。
buffer 峰值均未变化，未测 RSS。三例时间及 q04 内存预警保持开放。
本轮到此停止扩展统计复用。下一步按 q04 的固定计划核对执行和内存差距，避免用规划差值代替执行归因。

### q04 的执行与内存对照

2026-12-22，基线 `3c925bd2422` 工作区，保留并行改动。沿用 S0 数据、SQL、2 线程和 1 GB。
首先复核三个独立 CLI 进程各 14 份 profile。读表的 SQL PREPARE 受
`RequireRebindOfDataDependentPrepares` 影响，EXECUTE 仍有规划时间，仅取形态、行数和 buffer 指标。
native、cbo、plain 分别为原生、默认 CBO 和只禁用 partial_aggregate_pushdown 的 CBO。
每个模式的 14 次读数一致，连接输出分别为 200000、1000、200000，buffer 峰值分别为
5276192、7926856、5276192 字节。默认 CBO 在事实表上执行完美哈希分组，导出 1000 行状态，
连接后再用哈希聚合合并到 10 组。切换为连接后一次完美哈希分组时，额外 2650664 字节消失。
这能定位到方案差异，尚不能分摊到单个算子，未验证低内存准入或 RSS。

固定执行复用 S6 工具（本地归档） 的 Install、
物理根观察、完整结果比较和两窗口 ABBA 循环。临时驱动对同一只读夹具使用三个连接，
分别安装 Planner 原生物理计划及两种 CBO 选胜计划。只在固定夹具上解除重绑定，未修改产品行为。
库 SHA256 `86acc93f4b585e59ec92cf8f6e36b6887c00489c91d6335043750897537314aa`。
预热后静置 60 秒，关闭 profiler，每窗口每对 7 轮。186 次执行均命中安装的物理根，
列类型、行序和全部值与原生结果一致。[168 条计时](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_q04_fixed.csv)
只在同一对中比较，不与 CLI 毫秒值直接相减。

| 配对 | 前者中位 ms | 后者中位 ms | S6 差异门 ms | 结论 |
| --- | ---: | ---: | ---: | --- |
| native / cbo | 13.468 | 9.086 | 2.000 | 本组固定执行 CBO 较快 |
| native / plain | 12.631 | 12.051 | 2.000 | 未越门 |
| cbo / plain | 8.785 | 12.165 | 4.234 | 两个窗口差异较大，未越门 |

模型对 cbo、plain 的成本为 821397.60、1404698.49。未证明误排名，不调系数，不强制关闭下推。
结束本例计时。#9 继续保留规划与资源预警，下一步核对当前成本输入是否已包含同时存活的聚合状态和连接构建端。

### Q04 哈希聚合启动准入（2026-12-22）

S0 持久化夹具、两线程、6 MiB 下，关闭 profiler 连续三次 OOM。调用栈由
PhysicalHashAggregate::Sink 经 RadixPartitionedHashTable::CreateHT 到 GroupedAggregateHashTable::Resize，
在已用约 4 MiB 时申请 262144 个槽（2 MiB）失败。创建初始表发生在处理行和溢写之前。
原估算只在峰值需求计入每线程元数据块和 GetThreadLimit 留量，溢写准入可把这部分扣掉。
现对零行 MinimumReservation 也复用 RadixHTMemoryConfig::RequiredSinkReservation，
本例准入下限由 5 提到 6.875 MiB。与峰值取大，未重复加算。该值是保守预留，不能解释为实际占用。

单任务增量构建与定向回归约 205 秒，采样最高 72°C。含 cbo_grouped_join_memory 的五组测试
14 通过、零跳过，覆盖有无剪枝。CLI SHA256 为
`925ee5747220fef266317ea8c0e4ef21cbc1d9748c3275faf03e776fc5c29919`。
原生、CBO、禁用部分聚合下推的 CBO 在 5、6、8 MiB 下九组结果均通过 S0 oracle，无临时文件峰值。
CBO 前两档选直接连接，缓冲池峰值 5010504、5272648 字节，与原生一致。
8 MiB 仍选下推，连接输出 1000 行，峰值 7959624 字节。6 MiB 关闭 profiler 另三次均通过。
关闭本例启动故障，保留 #9 整体验收。恢复 #6 第 34 项物化 CTE 聚合复用，先核对缺失的候选。

### A6 同版复核 820ed4a7832

[矩阵差异](gporca_alignment_a5_family_audit.md#820ed4a7832-的矩阵差异复核)已核对，#6 保留带表
VACUUM 等动作入口与规则语义验收。复用[同版小语料协议](#同版小语料预警)，Linux reldebug，
工作区含并行修改，运行前后 tracked diff、夹具、驱动与二进制摘要一致。shell SHA256
`3f1a9e7412e4b8da86cc62d1f2321309ee7276cd0eeae911511c1238b8b6b647`，
libduckdb.so SHA256 `2ee9600db91a55f42e54c93326ed0c828af53719e2d5e4b05b66ed756ab56be5`。
单 worker、两线程，采样约 10 秒，最高 53°C。预热与计时共 704 组结果通过，
[616 条计时](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_s0_820ed4a.csv)已逐条复核。未追加独立 CLI 计时或 RSS。

| S0 | 规划 ms 原生 → CBO | 查询 ms 原生 → CBO |
| --- | ---: | ---: |
| q02 | 0.25 → 2.35 | 0.73 → 2.88 |
| q03 | 0.73 → 48.23 | 2.33 → 49.99 |
| q04 | 0.65 → 32.51 | 2.88 → 34.34 |
| q05 | 0.30 → 3.32 | 0.79 → 3.91 |
| q06 | 0.91 → 6.95 | 3.65 → 9.80 |
| q07 | 0.20 → 2.16 | 1.11 → 3.09 |
| q08 | 0.67 → 8.06 | 1.69 → 9.05 |
| q11 | 0.63 → 47.94 | 2.42 → 49.64 |

表内八例规划仍越门，查询由八例变为七例，q07 差值 1.981 ms 接近 2 ms 门槛。
q01、q09、q10 均未越门，q10 两侧均有原生优化计时。仅 q04 缓冲池越门，
5276192 → 7926856 字节，各例临时目录峰值为零。三条主要规划预警与上轮统计复用后量级一致。
不据此重开短查询复制归因。#9 继续核对产品语料、固定执行和正确性门，独立提交树仍待验证。

### A6 取消、恢复及固定聚合对照（680b4a96942）

与上一节同一工作区及二进制。单 worker、至多两线程，6 秒、采样最高 51°C。
cbo_top_key_cancel、guards、diagnostics、resume 四组及 cbo 目录下 avg_state_results、
aggregate_alternatives、aggregate_small_memory、native_grouped_distinct、native_limited_distinct、
native_ungrouped_distinct、materialized_aggregate_reuse 七份 SQL 共 14 项通过，零跳过。
shell、库、测试扩展与 bundle 前后哈希一致。仅证明此次定向取消和恢复，完整门仍开放。

[同版固定执行](gporca_alignment_a5_avg_sum_cost_audit.md#两组与密集样本同版对照680b4a96942)
确认两组 SUM 误选，控制行数和分布后 32 组收益方向相反。#5 保留状态更新机制核查，
不扩大样本，不以此替代 #9 产品门。原五行计划差异仍记录。

### #5 与 #9 分组更新排列（2026-12-22）

[两组误选已修正](gporca_alignment_a5_avg_sum_cost_audit.md#按组批量更新的排列成本)。
两组大输入保留 AVG，密集留出仍拆分。核对固定树时将 sum_no_overflow 计作一个 SUM 状态。
首版和修订版单任务构建及定向验证分别采样约 330、680 秒，最高 77、78°C。
Ninja 依赖记录中公共头对应的十个对象均已更新。修订后成本、剪枝、聚合实现等 62 项通过，
输出布局、共享、受限内存等交叉复核 13 项通过，两批均零跳过，存在重叠。
固定驱动重建及两批重放采样约 35 秒，最高 73°C。动态库 SHA256
`fcf9b1fb0a7ca81c726bdfd87e1c00919da6803f208fbe30fb5d7d68173e907c`，
shell SHA256 `fa03a7283d9652f3c4128f6fb3b6fb32438626a06d6edeaa444863eb737e76f7`。
到此结束该误选的机制调查，#9 继续核对受限 DISTINCT 并发与实际资源。原 AVG 文件、
独立构建和整体产品门仍开放。
上述验证基于 98db7489af9 加本次修改。推送前快进至 ea495a526fd，新增 RocksDB 扩展及测试未参与上述构建。

### #9 受限去重并发和峰值（2026-12-22）

[48 次定向对照](gporca_alignment_a5_limited_distinct.md#并发消费和原生峰值)已关闭 Task 10
对应项。12 次双线程探针都见证两个消费线程，合并结果可能超过 LIMIT，外层截断正确。
缓冲与分配读数回到查询前基线。此项保持容量和实际峰值分开。继续核对 #4 既有留出、
消费者阻塞、取消、重扫和资源门，不新增转读样本。

### #4 与 #9 消费者和留出准入（2026-12-22）

[阻塞、取消、同图重放和固定执行](gporca_alignment_a6_cte_admission.md#消费者唤醒和固定根复测)
已复核。留出固定共享相对原始快约 135 ms，超过 48 ms 分辨门。产品仍因回退预留选原始。
[交付正反例](gporca_alignment_a6_cte_admission.md#交付回退边界2026-12-22)已通过，读者计数无法保证直接交付，停止扩样。
继续保留条件内存、资源拒绝和环路降级，#4 尚未关闭。

### #6 表级 VACUUM 和 ANALYZE 输入（2026-12-22）

LOGICAL_VACUUM 有一个已绑定 DuckDB 基表输入时，StatementSink 选取输入计划，原生与固定构造
共用 BuildNativeVacuum。固定构造前按物理列号核对输入宽度、名称和含排序规则的类型。
无表语句没有可优化的子树，仍由原生路径处理。外部表不扩大准入。

Linux reldebug 下 [cbo_vacuum_input] 修复前失败于 ShouldOptimize，修复后验证有胜者、
单扫描、跨生成列的逆序物理列映射及实际执行。连同 [cbo_enum_input] 和 test/sql/vacuum/
下两份 SQL 共 4 项通过。两份 SQL 再以 cbo_sql_config.json 的 300000 预算强制 CBO，
2 项通过，无跳过，含局部统计更新、未选列保持、整表分析和嵌套类型。仅覆盖本行输入合同。

### #6 SET VARIABLE 查询输入（2026-12-22）

第 59 项按作用域和孩子数区分。普通配置 SET 在绑定时求值，无子树，保留原生入口。
变量赋值只接收一个已准入的查询输入，固定构造校验单列，复用原生 PhysicalSetVariable
在执行时检查行数并写入会话。没有把赋值动作放入 Memo。

Linux reldebug 下 [cbo_variable_input] 先在 ShouldOptimize 失败，接入后验证固定计划有胜者、
单扫描、准备阶段不写入、多行标量子查询失败后旧值不变、再次执行读取新增数据。
连同 [cbo_vacuum_input] 和 test/sql/variables 下 test_variable_assignment、test_variable_syntax、
test_variables 共 5 项通过。三份 SQL 以 cbo_sql_config.json 预算 300000 再跑，3 项通过，无跳过。

### #6 数据库复制的有序写入（2026-12-22）

BindCopyDatabaseData 的多表 INSERT 和 EXPORT 的多表 COPY 共用有序动作处理。
限单列、禁止乱序的 UNION ALL，各分支必须为同一种无 RETURNING 的动作并分别通过准入。
原生导出仍检查表数和目标文件。各输入共享查询预算，保留绑定顺序，不对写入动作做集合变换。

Linux reldebug 下 [cbo_database_input] 修复前失败于 ShouldOptimize。修复后在可选预算 1、
两线程、关闭插入顺序偏好时，固定根禁止乱序，有两路扫描。父子表外键、重复行、NULL、
重复复制失败后行数不变均通过。连同 [cbo_export_input]、[cbo_variable_input] 和唯一索引复制共 4 项通过。
另以 cbo_sql_config.json 预算 300000 执行 test/sql/copy_database/*.test，12 份通过，无跳过，
含跨模式同名表和多级外键顺序。未运行 TPCH 慢测。模式复制继续走原生目录动作。

### #6 DISTINCT 直接位置键（2026-12-22）

[第 36 个物理分派的旧逻辑输入](gporca_alignment_a5_distinct_entry.md#直接位置键复核2026-12-22)
已修复公共规划时的列裁剪内部错误。默认与开发 CBO 原预算下 DISTINCT SQL 各 23 份通过。
保留未知布局和扩展后插入节点的分派，直接位置键结论不外推到任意已物理绑定的表达式。

[计算键中的位置引用](gporca_alignment_a5_distinct_entry.md#计算键中的位置引用2026-12-22)
也已修复，范围限 DISTINCT 键内共享输入作用域的列引用。祖先算子及 lambda 局部槽不在转换范围。

### #9 Memo 输出布局的失效范围（2026-12-22）

Linux reldebug，7e2af89c3f2 与原工作区并行改动。S0 q03、q04、q11 各 48 次 EXPLAIN，
指令地址分散且约三成落在主程序之外，补采同组调用栈。按进程 CPU 时间每 1 ms 采样，
栈深上限 64，按栈内是否出现函数计数，包含启动开销。各行有重叠，不可相加。

| 栈帧 | q03 | q04 | q11 |
|---|---:|---:|---:|
| 总样本 | 2710 | 1659 | 2490 |
| NativeRuleSearch::ApplyRule | 984 | 659 | 1109 |
| Memo::GetCachedOutputBindings | 258 | 98 | 268 |
| Memo::ExtractGroupPlan | 224 | 85 | 238 |

原先任一组归并都令全 Memo 输出布局缓存失效。定向例中，归并后仅读取独立投影的绑定与槽位，
MemoProfile 的 REMAP 由 9 增至 11。复用 InvalidateLogicalProperties 沿逻辑父边更新的版本，
只认规范组当前版本。归并更新本组及传递父组，回滚恢复旧版本，临时版本不会重用。
直接增加等价成员保留代表树，仅同步原本有效的缓存。保留首次归并后新组的完整布局提取，
不改变搜索额度、规则、候选资格或执行路径，不新增缓存字段。

[交错测量](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_memo_layout_locality.csv)复用 S0 SQL、设置、结果校验和 profiler。
A、B 均启用开发 CBO，分别为修改前后 shell，SHA256 依次为
9b6e6cec7e574f42a0d0da69b7ca496d5059f09c511343d50bf3b784de20a10b、
59d2b3bd6a72f3ffa5d40d825bd58514e32521c1178dd73334f78f7946e396fb。
同库每例按 ABBA、BAAB 顺序，每进程预热一次、测七次，每侧 28 次。320 组结果通过。
下表单位 ms，噪声带取 A 两窗中位差和各窗 MAD 最大值的三倍。

| 例 | 规划 A → B | 规划噪声带 | 查询 A → B | 查询噪声带 |
|---|---:|---:|---:|---:|
| q01 | 0.408 → 0.344 | 0.040 | 0.487 → 0.409 | 0.047 |
| q03 | 48.531 → 47.065 | 6.042 | 50.197 → 48.802 | 6.947 |
| q04 | 32.633 → 32.365 | 2.275 | 34.361 → 34.271 | 2.364 |
| q08 | 9.663 → 8.774 | 8.268 | 11.051 → 10.294 | 6.774 |
| q11 | 48.528 → 46.005 | 1.870 | 50.367 → 47.810 | 2.136 |

q11 规划及查询降幅超过噪声。q03、q04、q08 不宣称墙钟收益，q01 标量对照差异不归因于归并。
各例缓冲池峰值不变，临时目录峰值为零，未测 RSS。q04 仍高于原生缓冲池门槛。

定向 87 项、相邻 3 项、补核阶段归并闭包与分组连接等 6 项均通过，零跳过。
独立组 REMAP 增量由 2 降到 0。单任务构建采样最高 75°C，测量最高 62°C。
本轮缓存优化结束。与原生规划仍有数十毫秒差距，保留 #9 性能门，后续优先核对产品语料的正确性和固定执行，
不以本次局部测量代替独立提交树验收。

### #9 三表分组的固定执行（2026-12-22）

q03 与 q11 共用 SQL，关闭连接顺序和方向后仍有规划预警。复用 S0 数据、独立结果和 S6 固定根工具，
在同库、相同线程及内存设置下配对原生与开发 CBO，再比较两种 CBO。只核对执行是否另有显著损失和结果差异。
一次双窗口，沿用差异门，不追加搜索参数组合。固定执行不含规划、准备和打印。

测量基点 17473dca9e2，含原并行修改。Linux reldebug，实际链接的 libduckdb.so 前后 SHA256
为 ab6a41a5567df420dbfcd7771aea93195d71b010a001a23329d9d4d6a1bc84dc，
临时驱动源码 b2568681a23cad79d5305dd95d6ddc1255c1bc6069ddb38537bc234d68fa1759。
首次编译调用了 QueryResult 不提供的 GetValue，改由 Collection 读取后执行。
复用 Q04 的固定根观察和逐值校验。两线程、1 GB、5 秒查询上限。先构造 q03 原生与 CBO（0、1），
再全局禁用 join_order 和 build_side_probe_side，构造 q11 原生与 CBO（2、3）。
每个连接单独安装已选根，仅在固定夹具禁用重绑定，执行阶段不再选计划。
q03 均先连小表，原生 dim 在左，CBO small 在左。q11 均先连接 fact 与 dim。
四棵树均为两层哈希连接和完美哈希分组。两种 CBO 模型成本分别为 1408587.55 和 2005779.93。

每根先执行两次，静置 60 秒，两窗口各再预热两次，每对每窗口七轮 ABBA。
192 次执行与根观察次数一致，类型、10 行顺序和逐值通过，原生对照已按 S0 独立计算核对三列。
[168 条计时](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_join_fixed.csv)逐条核对顺序、数量及有限正值。
沿用 S6 配对门槛，每对取前者中位数的 10%、2 ms 和三倍噪声中最大值。
噪声取两侧 MAD 及各自跨窗口中位差的最大值。采样最高 37°C。

| 配对 | 前者中位 ms | 后者中位 ms | 噪声 ms | 差异门 ms |
|---|---:|---:|---:|---:|
| q03 原生 / CBO | 9.351 | 8.785 | 0.173 | 2 |
| q11 原生 / CBO | 10.200 | 9.508 | 0.110 | 2 |
| q03 CBO / q11 CBO | 8.766 | 9.551 | 0.140 | 2 |

三对均不可区分。没有依据为这两例调整连接定价，结束固定执行对照。未测 RSS、I/O 或溢写，
不把此处 prepared 耗时与 CLI 相减。规划差距仍开放。下一步核对 #9 原有正确性失败和实际覆盖。

### #9 原生计划与结果门复核（2026-12-22）

沿用 17473dca9e2 对应工作区的 Linux reldebug，含原并行修改，之后同步的 RocksDB 变更未重编。
shell SHA256 为 59d2b3bd6a72f3ffa5d40d825bd58514e32521c1178dd73334f78f7946e396fb。
shell、库、test 扩展和测试 bundle 前后哈希一致。使用现有 SQL runner、一个 worker、两颗逻辑 CPU
亲和性及初始 max-threads 2，文件内显式设置保留，setop 可设 4 线程，递归探测可设 8 线程。
三批最高采样 47°C，短批次采样不代表瞬时峰值。采用[开发配置](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_grouped_distinct_work_v1/original_cbo_config.json)，
预算 300000，未强制指定物理实现。默认、开发模式均无跳过。

| 原文件 | 默认 | 开发 CBO |
|---|---|---|
| test/optimizer/partitioned_execution_coverage.test | 通过 | 通过，含旧第 44 行 |
| test/sql/setops/compression_expression_collation.test | 通过 | 通过，含旧第 69 行 |
| test/optimizer/setop_all_aggregate.test | 通过 | 旧第 64 行嵌套列通过，第 90 行首次失败 |
| test/optimizer/avg_rewrite_profitability.test | 通过 | 第 38 行首次失败 |

第 90 行两侧扫描均有 i = 7，实际为双窗口加 ANTI 哈希连接，期望 Union、Group By 和 Unnest。
第 38 行保留 avg(x) 和 sum_no_overflow(x)，未按断言拆分复用。两份整文件仍失败。
不凭计划形态差异调整成本系数。上表只更新这些文件的本地证据，不替代历史版本记录或独立提交树验收。

为核对首次失败以后的结果，在本地副本中仅将 EXPLAIN 查询块变为执行原 SQL 的 statement ok，
其余语句、期望值、排序和循环不变。按同一开发配置运行五份副本均通过，零跳过。
以下数目按源文件 query 块统计，未展开循环。副本的 EXPLAIN 成功仅说明可执行，未验证计划文本。

| 文件 | EXPLAIN 块 | 其余结果块 |
|---|---:|---:|
| avg_rewrite_profitability | 25 | 10 |
| setop_all_aggregate | 57 | 90 |
| recursive_cte_key_probe | 12 | 36 |
| recursive_cte_key_union_plan | 5 | 0 |
| test_between_tostring | 16 | 9 |

后三份原文件本批未重跑，既有部分键候选和投影表达式计划缺口仍开放。
设置变化或降级可能令部分语句走原生路径，结果一致不证明每条语句都走 CBO。

五份诊断共 145 个非 EXPLAIN 结果块通过。下一项按 #9 复核宽聚合与资源预警。

### #9 长串聚合的公共表达式共享预警（2026-12-22）

[原三轮记录](gporca_alignment_a5_6_cse_planning_work.md#客户端结果)中 wide_aggregate 两轮规划越门。
按[客户端协议](gporca_alignment_a5_6_cse_client_measurement.md#输入和采样)复用原六例、
A/A 与 ABBA、独立结果校验和阈值。两个进程串行测量，仅当长串聚合规划预警不一致时再加一轮。
核对总耗时、规划和资源后结束；不重启短查询复制归因，不从跨版本非交错数据推断提交收益。

[两轮结果与输入](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_cse_product_recheck.json)共 552 个样本，顺序、
结果和列元数据通过，单线程单 CPU，最高采样 61、60°C。复用 17473dca9e2 工作区库，
前后库及脚本指纹不变。下表为同一开发 CBO 下开启减关闭的中位数差，单位 ms。

| 用例 | 规划 | 总查询 |
|---|---:|---:|
| 宽投影 | +0.495 / +0.473 | −2.143 / −1.739 |
| 长串聚合 | +0.509 / +0.510 | −4.945 / −5.305 |
| 短串 | +0.303 / +0.303 | +0.306 / +0.310 |
| 无重复 | +0.020 / +0.004 | −0.409 / −0.073 |
| 单行过滤 | +0.468 / +0.472 | +0.472 / +0.475 |
| Unicode 留出 | +0.492 / +0.509 | −64.220 / −64.722 |

长串聚合连续越过 0.5 ms 规划门，Unicode 第二轮越门，均保留预警。两组总查询两轮均超过改善门，
缓冲池峰值从 52314560 降至 48075200 B。各例均未触发总查询退化，扫描行数和行组数两侧峰值相同，
无溢写和临时目录占用，未测 RSS。两轮主例结论一致，结束本次复核。保留共享候选及现有门槛。

### #9 当前 CBO 集成门范围（2026-12-22）

Memo 布局失效变动可影响所有读取组输出的规则和计划构造，另有跨族入口及代价变更。
定向 96 项没有覆盖各族组合及历史 TopKey 取消的整批交付。上次 780 项清单缺新增测试，
其 Q16 原预算失败及此前热中止前的 TopKey 失败均须保留。当前改动和定向审查稳定，
冻结本工作区 [cbo] 的 1304 项（1269 个编译用例、35 份 SQL），只执行此选择一次，
包含 TopKey 取消、Q16、重绑定、资源及错误恢复。按名称分为不重叠批次，逐批核对实际选择，
单 worker、两颗逻辑 CPU，开启温控，零重试。统一验证替代各族分别扩大回归。
含两份本地未跟踪的聚合内存 SQL，单列识别，不替代干净提交树。暂不执行默认全库及配置长跑。

### #9 分批集成结果（03610368d65）

[分批结果和指纹](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_cbo_gate_0361036.json)共 1301 通过、3 失败、0 跳过。
按 --list-tests 的 [cbo] 顺序每百项一批，末批 4 项，14 批实际选择与分派清单一致，无重复。
源码身份工具覆盖 20747 项，前后清单摘要及运行文件一致。单 worker、CPU 0/1、零重试，
批前低于 65°C，最高采样 71°C。测试启动设置为 --max-threads 2，SQL 含本地 aggregate_memory.test_slow 与
aggregate_small_memory.test，两份均通过。验证基于含独立改动的现有 reldebug 产物，
未将后续远端 RocksDB 测试变更计入。独立提交树及默认、配置门仍开放。

- 第 0 批 cbo_function_resume 在 2、7 单位分段与连续搜索的跨来源顺序不一致。
- 第 2 批 cbo_client 的 cc_cached 执行未见预期嵌套循环连接。
- 第 4 批 cbo_empty_cte 的单次和两次消费未内联。该批唯一失败为该项。
- 同批 cbo_top_key_cancel 已执行通过。结合[单、双 CPU 定向记录](gporca_alignment_a6_source_registry.md#topkey-中断交付复核)，
  本轮任务间取消交付与恢复复核完成，历史失败原因仍未确定。第 12 批 Q16 两项通过。
  其余三项按真实失败追踪，不以单项通过改写本次集成结果。

### #9 集成失败修复

- 空 CTE。用现有 OptimizePhysicalSelectionForTesting 入口，单引用和双引用在开关剪枝下均有内联、
  自适应及固定物化候选，原定价均为零，平局按注册顺序保留 CTE。PhysicalCTE::BuildPipelines
  即使零行也创建生产者子管线。复用 CostOperation::CTE 的启动工作，最终定价以一次生产者调用为下限。
  这是 CPU 工作量代理，非实测时间。已有工作达到一单位时不变。下界、内存、读写、强制物化和禁用开关不变。
  原 cbo_empty_cte 断言保持。H=1 未改执行，H>1 无新增证据。
- 缓存 PREPARE。原常量等式被化简，直接读取缓存根确认 CROSS_PRODUCT，剪枝开关下选胜成本均为
  13.0049，原比较连接为 16.0039。保留原 SQL 并核对交叉连接，补非恒定不等式的嵌套循环。
  两例分别检查三次执行的缓存对象、物理根身份、回调次数和两列值，保留原参数验证。
  不因旧断言要求嵌套循环而阻止等式化简。
- 宽 AVG。NativeCandidateSink 按发布前后 Memo 版本记录 invalidates_all。原断言只在 1 单位时
  容许跨来源交错，2、7 单位时同样有两条返回来源表达式的记录交错。统一按实际影响核对。
  改变 Memo 或返回不同表达式的记录按全序及版本比较。全部记录按来源稳定比较，含重复、目标、映射及失效状态。
  另比最终版本与生成工作。沿用 InspectCostGraph，将 1、2、7、63、64、65 各档剪枝开关下的
  成本图、胜者和两次固定执行都与连续搜索对照。原 20000 探索、300000 选优额度保持。

单任务增量构建及验证。第一次 98 项通过，上述三例均通过，缓冲交付单测仍按零行零工作断言，
四种布局均为 1 对 0。改为零行精确检查一次调用，保留非空原公式和传输、预留、下界检查。
第二次 105 项通过，含原三例、成本、TopKey、固定交付与原生空 CTE 文件，另两份 SQL 原开发配置通过，
均无跳过。两次最高采样 73、61°C。此处是失败项与相邻复验，未重跑全清单。后续在版本稳定时复核整体验收。
提交前快进同步 2cbc5644da4 的独立 selfevol 更新，以上运行不包含该更新。

### #7 E6 分层投影与 E7 相邻过滤（2026-12-22）

#9 已完成这一批集成失败复核，#4 的重启条件未变化。按 E6–E8 顺序消费 #9 证据。
[原六例两轮的逐层投影](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_cse_layers.csv)核对输入、样本指纹、
192 个 profile 的 SQL、查询时间和每侧算子布局。按根到叶编号，单位微秒。
共享侧宽投影与单行过滤的外层投影分别最多 0.855、0.283 微秒。长串聚合的中间投影
两轮中位数 123.708、129.948 微秒，单次最高 169.077 微秒，Unicode 留出最高 37.598 微秒。
无重复与便宜对照没有新增投影层。

PhysicalProjection::InitializeOutputChunk 对 BOUND_REF 已跳过向量分配。即使把整个外层的算子计时
都算作可节省工作，仍小于 2 ms 总查询门，且聚合前的加法不能删除。该估算不含执行器外的调度、
规划和额外内存影响，不证明融合实现无收益。当前不新增执行器临时槽。E6 保留，出现原对照中
可归因的调度或分配热点再复核。

E7 先比较等价 SQL 能否产生相邻 Filter 和 Projection 的独立及共享布局。若可行，按同库同设置、
单线程、NULL 输入、高低通过率和全过滤对照核对结果、实际算子、总耗时和缓冲池。
本阶段只验证相邻边，排除 Join、窗口、跨聚合和跨 Exchange 的移动。若有显著收益，再决定规则接入。

预检确认直接 SQL 在默认设置会下推到扫描，显式投影别名可保留计算列。复用客户端 runner 的
查询、校验、计时和汇总，固定 32768 行、每 11 行一个 NULL，其余长 1034 字节。按末位数字小于
9、1、0 筛选，比较原 SQL 和显式投影别名；分别在默认及双方禁用 filter_pushdown 下各一轮，
同一 CBO、256 MB、单线程单 CPU，预热后沿用 A/A、ABBA、profile 和原噪声门。
仅在结果、布局和资源核实后判断是否值得接规则。全过滤的 SUM 用 COALESCE 显式校验零。

[六组对照](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_filter_projection_position.json)共 276 个记录，结果均符合非 NULL
通过行数乘 1034。local 表示双方禁用 filter_pushdown。高通过率下默认耗时从 32.275 降至
20.839 ms，local 从 31.136 降至 20.376 ms，均越过收益门。低通过率仅节省 1.596 和
1.229 ms，全过滤节省 0.504 和增加 0.172 ms，均在门内。各组 B 的缓冲池峰值未增加，双方无落盘。
物理计划显示 B 在过滤前计算 v 并在过滤后复用。A 的聚合输入投影可能由物理构造生成，
本结果仅证明高通过率存在收益，未验证逻辑规则可匹配或自动选胜。E7 保留至 P2，
届时先核对逻辑输入及选择率定价。停止本轮扩样，恢复 #4 的交付保证审查。

### #9 跨族变更后集成复验范围（2026-12-22）

1076f22e9a4。上次 03610368d65 的 1304 项尚未包含空 CTE 定价、缓存 PREPARE 和分段
AVG 修正后的组合，也缺新增 10 个编译用例和 8 份 SQL。此后 Memo 共享输入、过滤重绑、
候选合法性、连接表达式、统计传播后裁列均跨族影响固定构造和选胜。修复后的 105 项及各族定向、
相邻验证无法覆盖跨规则组合、取消恢复及重绑定，当前代码已稳定。以一次 [cbo] 集成代替多轮分族扩大。
按现有 reldebug 清单冻结 1279 个编译用例和 43 份 SQL，14 个不重叠批次逐项验证选择，
单 worker、两颗逻辑 CPU、温控、无重试。前后核对工作区源码及运行文件摘要。
保留本地未跟踪的两份聚合内存 SQL 身份，独立提交树、默认全库、配置及性能门另计。

### #9 跨族集成结果与空生产者启动成本

[1076f22e9a4 分批结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_cbo_gate_1076f22.json)共 1321 通过、
1 失败、0 跳过。逐批选择并集与冻结清单一致，1322 项无重复。selection_sha256 按去表头的
TSV 行排序，以换行连接后计算。20769 项源码及运行文件摘要前后一致，最高采样 73°C。
上次失败的宽 AVG 分段恢复、缓存 PREPARE 和空 CTE 内联已通过，TopKey 取消恢复及 Q16 两项通过。
两份本地聚合内存 SQL 均通过，不能计作独立提交树证据。

第 7 批唯一失败为 cbo_pruning_prices 中被支配的物化方案触发有序生产者请求。
剪枝开关和两档无序工作量下胜者均为实现 4，保留排序 enforcer。生产者 2 加排序 10、消费者 2，
子成本仍为 14。CTE 零行时最终定价还包含启动管线的 1 单位，原断言将总价固定为 14。
新增子成本 14 的检查，总价精确检查 15，保留原选择和排序检查，未修改生产定价。
增量重建后 cbo_pruning_prices、cbo_stage_retry、cbo_empty_cte 共 6 项通过，零跳过。
只复验受影响项，不回写整批结果。后续独立提交树仍须复验，AVG 原生计划断言另按原门保留。

### #9 统计裁列后同版复验范围

d7b5528b288，沿用 S0 的 11 条固定 SQL、原门槛和两窗 ABBA，同一 shell、库及夹具开关对照一次。
820ed4a 后有连接表达式准入、共享候选、CTE 过滤及统计裁列变动，涉及连接、聚合、窗口及
共享输入。定向计划和结果验证不含总耗时、缓冲池及临时目录。保留标量、嵌套及表函数对照，
不再逐个算子另测。只判断当前差距，不从跨版本时间差推断改动收益，不重开复制归因。

### #9 同版复验结果 d7b5528b288

Linux reldebug 工作区，含并行开发改动，前后源码、驱动、夹具及二进制指纹一致。
shell SHA256 为 8c720444c291022c5387757cc09ac9d5533761205c6760be38dbb7ff939d47ed，
库为 ca87538e0eb7c999b07047356979e3d29ecca0dd4aff906e001f83f8fa31d7e4。
两线程、1 GB，最高采样 59°C。704 次结果校验通过，含预热。逐条核对
[616 条计时](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_s0_d7b5528.csv)的顺序、分项合计和资源数值。
每侧 28 次中位数，按[同版小语料协议](#同版小语料预警)检查。未测 RSS 或独立 CLI 耗时。

| 样本 | 规划 ms 原生 → CBO | 查询 ms 原生 → CBO |
| --- | ---: | ---: |
| q02 | 0.252 → 2.362 | 0.729 → 2.885 |
| q03 | 0.742 → 46.476 | 2.341 → 48.132 |
| q04 | 0.579 → 31.520 | 2.731 → 33.168 |
| q05 | 0.301 → 3.290 | 0.803 → 3.789 |
| q06 | 0.357 → 2.720 | 1.386 → 3.812 |
| q07 | 0.213 → 2.287 | 1.177 → 3.297 |
| q08 | 0.646 → 8.325 | 1.665 → 9.302 |
| q11 | 0.616 → 45.488 | 2.401 → 47.252 |

表中八例两项均越门。q07 查询差 2.120 ms，前次 1.981 ms，接近 2 ms 门，未证明新增退化。
q01、q09、q10 未越门，q10 两侧均有原生优化计时，不计 CBO 覆盖。仅 q04 缓冲池越门，
5276192 → 7926856 B，与[部分聚合对照](#q04-的执行与内存对照)一致。临时目录峰值均为零。
#9 仍未通过。未发现新的复制或固定执行热点，不调整成本系数。下一项按现有 E7 高通过率
对照核查逻辑输入能否匹配、选择率能否区分，低通过率和全过滤沿用原控制组。

### #9 归并后哈希路径复核

[4540476d79d 的 E7 对照](gporca_alignment_a5_6_expression_sharing.md#e7-相邻过滤的自动共享)已完成，停止扩域。
旧栈中 HashGroupExpression 直接进入布局读取或重映射的样本占 q03 的 252/277、
q04 的 99/106、q11 的 261/275。旧采样早于布局缓存修改，无法证明当前仍有相同开销。
复用原 S0 只读库、采样器和温控入口，每例 48 次 EXPLAIN 一轮。区分标量哈希与输入归一化，
仅当当前栈仍有集中开销且能保持原有绑定、预算与恢复语义时继续，禁止据此扩充标量搜索域。

Linux reldebug，4540476d79d 与原并行工作区。shell SHA256
`749c0d48ae36f9ccba554a406ffffb20fdffc766127138569e87ca5a5247ad4d`，夹具
`82a813409bce87830a2ca83d0a1a3468a2d8696a806339740ae4fd8071d53785`，前后相同。
两颗逻辑 CPU，2 线程，1 GB，三组均正常结束。每 1 ms 进程 CPU 采样，深度 64，
统计包含指定帧的栈数，含启动，行间重叠。直接调用行仅看 HashGroupExpression 的相邻内层帧。

| 栈 | q03 | q04 | q11 |
|---|---:|---:|---:|
| 总数 | 2842 | 1683 | 2339 |
| Memo::HashGroupExpression | 238 | 65 | 120 |
| 直接调用 GetCachedOutputBindings | 96 | 39 | 76 |
| 直接调用 CopyOperatorWithRemappedInputs | 111 | 17 | 35 |
| SearchEngine::State::PrepareCost | 737 | 403 | 625 |
| CostContext::DeriveStatistics | 435 | 176 | 306 |
| NativeStatisticsSnapshot 构造 | 212 | 67 | 149 |
| BinarySerializer::Serialize&lt;BaseStatistics&gt; | 167 | 55 | 120 |

归一化仍占哈希路径多数，不能把整个哈希路径算作重复标量计算。三例更集中的公共路径是
准备成本时派生统计。优先核查冻结统计的重复序列化，保持完整元数据相等、哈希、失效和中断语义。
仅凭采样不能推断可节省的墙钟时间，也不能关闭 E8 或 #9。

复用 GetPlanStatisticsSnapshot 的代表输入证明。普通比较连接与一元算子相同，
两个输入均为本 provider 对应组的规范快照且代表父快照已存在时，可跳过整次派生和元数据序列化。
集合操作仍读取来源信息，不纳入。先测左右输入独立替换、作用域、错位、过期及工作量，
再跑统计、连接与 Q16 相邻用例。原五例 q01/03/04/08/11 复用同库 ABBA、BAAB，
每次预热 1 次测 7 次，核对结果、规划、总耗时和资源。无工作量改善或明确退化则撤回。

3a23af650c8 加本批改动，保留并行工作区。修改前 [cbo_join_snapshot] 的身份与两项工作量断言失败，
两侧均为 32 个必需工作单位。修改后规范输入返回同一父快照，独立替换任一输入都重新派生且值相同，
工作量严格高于复用。外层作用域不复用，交换输入和回滚后访问均拒绝。Linux reldebug 单路构建，
[cbo_statistics]、[cbo_q16_cost_graph]、[cbo_join_graph_pricing] 合计 65 通过、0 跳过，构建及测试采样最高 77°C。

[交错测量](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_join_snapshot.csv) A 为上文采样 shell，B SHA256
`a29baaaf25b9fa2a50a07d1244d9f042902c2b429ee419cf2a01d199abd149f8`，前后校验一致。
两侧开发 CBO，S0 原设置及结果核验，含预热共 320 组结果通过，280 份计时。
下表为中位数 ms，噪声带为 A 两窗中位差与四窗各自 MAD 的最大值乘三。

| 查询 | 规划 A → B | 噪声带 | 查询 A → B | 噪声带 |
|---|---:|---:|---:|---:|
| q01 | 0.357 → 0.359 | 0.124 | 0.424 → 0.433 | 0.196 |
| q03 | 47.458 → 46.750 | 4.522 | 49.391 → 48.471 | 4.256 |
| q04 | 32.231 → 32.315 | 31.427 | 34.116 → 34.147 | 32.093 |
| q08 | 9.762 → 8.339 | 4.481 | 11.438 → 9.911 | 8.773 |
| q11 | 47.375 → 46.453 | 9.406 | 49.160 → 48.280 | 9.559 |

各例缓冲池峰值中位数相同，临时目录峰值中位数均为零。差异均在噪声内，尤其 q04 波动大。
仅确认定向派生工作减少，不宣称墙钟收益。停止这条统计复用路线，#9 规划门仍开放。

### #9 AVG 原计划差异归因结束

[剩余十条原始 SQL](gporca_alignment_a5_avg_sum_cost_audit.md#剩余原始-avg-计划的固定执行核查)
均有保留与拆分两种可执行根，拆分在两轮中均较慢。结合既有第 38、170 行证据，
12 处小样本差异已完成固定执行归因。保留开发配置原文件失败记录和独立提交树复验，
不以固定执行替代整份验收。仅在新的实际误选、结果或资源证据出现时重开定价调查。

### #7 E8 标量 Memo

[同域冻结身份与三种合法父子组合](gporca_alignment_a5_6_expression_sharing.md#e8-冻结标量身份与搜索边界)
已验证，保留现有轻量表示。独立 Scalar Group 仅在出现现有关系候选无法表达的独立标量选择时重开。
#7 回到 E6、E7 既定边界，#9 规划性能仍未通过。

### #7 E7 相邻过滤收尾

[相邻边反例和输出身份](gporca_alignment_a5_6_expression_sharing.md#e7-相邻边的反例与输出身份)
已验。E6 保留调度或分配热点的重启条件，E8 不再扩展。#4 仍缺执行端准入保证，
没有新证据时不追加转读样本。回到 #6，按已有矩阵优先处理可复现的结果错误、缺失路径和资源风险，
随后按 #9 同版复验。AVG 固定执行归因、历史集成通过数均不能替代产品验收。

### #6 S0 q10 与 LATERAL 求值顺序

[UNNEST 表函数与左侧输入过滤](gporca_alignment_a5_table_in_out.md#unnest-表函数与左侧输入过滤)
已验证 q10 两档预算下的固定执行，并修复左侧过滤晚于列表转换的错误。
#9 复验须用新路径重新测量 q10。旧版未越门记录不代表 CBO 性能。

### #6 条件聚合候选覆盖

[第 36、37 项后续语句](gporca_alignment_a5_family_audit.md#第-3637-项后续语句与连接上的条件聚合)
发现并修复了入口 CASE 改写阻断连接下部分聚合的问题。第 582 行已在后续副本通过。
开发配置原文件的三处计划断言仍保留，不能将结果对照计作整份通过。

### #6 外连接计数下推

[第 35 项外连接非保留侧计数](gporca_alignment_a5_family_audit.md#第-35-项外连接非保留侧计数)
已接入单侧候选竞争，左右连接下的 COUNT(*) 和 COUNT(列) 均验证未匹配行补值。
保留双侧预聚合、投影融合与原文件第 75 行的选胜核查。

### #6 双侧预聚合

[第 35 项双侧预聚合](gporca_alignment_a5_family_audit.md#第-35-项双侧预聚合与重复次数)
已验证候选生成、两侧重数与重复探索。第 508 行的选胜仍开放，先核对重复键连接的行数低估，
再验证大计数。投影融合和第 75 行仍保留。

### #6 重复键估算复核

[单键与反例](gporca_alignment_a5_family_audit.md#第-35-项重复键估算的边界)已把双事实表连接
的估算从 5000 修正到 555555，实际 500000。三表的第 508 行及大计数仍未选胜，保留在 #5/#6。
本轮到此停止扩大局部统计规则。回到 #1、#2 已有枚举、恢复及属性证据的缺口核对，随后处理
#4 的资源准入。新性能分支须有可归因的产品影响、投入上限与关闭条件。

### #1 近期聚合规则的闭包复核

[单侧和双侧预聚合的分段探索](gporca_alignment_a6_late_binding_barrier_resume.md#单侧和双侧预聚合的分段探索)
已补齐连续无剪枝对照和固定胜者执行。定向与相邻共 19 项通过。此样本无需新增搜索机制。
#2 接着核对固定子计划更换时统计、布局和缓存失效的现有实证，未发现反例前不扩大复制优化。

### #2 固定输入统计与布局

[等行数替换验证](gporca_alignment_a6_memo_property_handle.md#相同行数下替换连接键统计)已通过。
近期连接估算不需要额外的属性来源或缓存。下一步按 #4 已有交付回退边界核查执行器约束，
没有新增证据不重跑留出计时，也不降低共享预留。

### #4 交付边界与 #6 重复规则

相对 3e23ddc0ca5，执行器 ResolveExternalInputs 仍在管线建图后判环并恢复物化，
成本端保留备用工作表。没有可重启准入调整的新证据，保留 #9 留出风险。
[第 27 项过滤 MARK](gporca_alignment_a5_family_audit.md#第-27-项-in-改写后的过滤-mark)
补齐 IN 后的 SEMI 竞争。相邻 SQL 暴露相关子查询的输入准备失败，优先处理该执行阻断。

### #6 相关子查询二次准入

[混合哈希键](gporca_alignment_a5_family_audit.md#相关域下推后的混合哈希键)已修复相关域下推后
无物理实现的问题，原失败 SQL 文件全过。关闭该执行阻断。第 27 项 Delim 消除后的过滤 MARK
仍需独立核对，原 TRY 文件的 MARK 选胜差异留在成本回核。

### #6 第 27 项 Delim 后续规则

[存在性判断](gporca_alignment_a5_family_audit.md#第-27-项-delim-消除后的存在性判断)与 IN 后续规则
均已验证候选及独立开关。第 24 行剩余非空证明和第 46 行嵌套计划差异保留。结束本轮重复 MARK
规则核查，后续依赖已有属性或实际误选证据，不继续扩充局部匹配。

### #6 双侧预聚合选胜

[放大连接的阶段调度](gporca_alignment_a5_family_audit.md#第-35-项放大连接的阶段调度)在现有预算内
恢复第 508 行及大计数选胜。两个分组各 49 亿，定向与相邻 11 项、两段原 SQL 通过。不同绑定的
等价键低估保留在 #5，投影融合和第 75 行仍开放。

### #6 窗口输出裁列

[嵌套投影的窗口输出与副作用](gporca_alignment_a5_family_audit.md#嵌套投影的窗口输出与副作用)
修复未使用的窗口参数导致查询失败。已验证零预算、易变调用次数、有效错误、禁用开关和固定分区计划。
原始 unused_window_columns.test 在开发 CBO 下整份通过。其余列需求传播差异继续保留原门。

### #9 窗口与聚合迁移后的集成验收范围

93fda4b9e1b。对照 1076f22e9a4，新增 20 个编译测试及两份 SQL，另有一个设置表测试改名。
连接重复键估算、双侧预聚合、阶段调度、MARK 简化、扫描绑定和窗口列需求已经同时改变。
窗口裁列首版实际破坏固定分区构造，原 1322 项未包含这些组合，也未覆盖空生产者断言修正。
当前定向及相邻验证已稳定，仍缺跨族恢复、重绑定、取消及原预算下的组合验证。
用一次 [cbo] 清单代替按算子继续扩大回归。冻结 1299 个编译用例与 45 份 SQL，14 批互斥，
复用原分批脚本并逐批核对选择，单 worker、两颗逻辑 CPU、温控、零重试，前后校验源码与运行文件。
两份本地聚合内存 SQL 仍单列，独立提交树和产品性能另验。期间不并行构建或测试。

### #9 工作区集成结果 93fda4b9e1b

[14 批验收摘要](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_cbo_gate_93fda4b.json)共 1344 项通过，0 失败、
0 跳过。逐批选择的并集与冻结清单一致且无重复。selection_sha256 沿用上轮去表头、逐行排序、
换行连接且不加末尾换行的口径。20771 项源码记录与运行文件指纹前后一致，最高采样 73°C。
覆盖上轮空生产者定价断言、Q16 两项、TopKey 取消恢复和新增窗口裁列。单轮通过不能排除间歇竞争。

其中 aggregate_memory.test_slow 和 aggregate_small_memory.test 是本地未跟踪输入。
此处仅关闭该工作区的 [cbo] 集成复验，独立提交树、性能和产品矩阵仍开放。
[四份裁列诊断](gporca_alignment_a5_family_audit.md#四份裁列原例的结果与计划分离)单独计数，
不替代原计划门，也不计入上述 1344 项。

### #9 S0 表函数准入后的同版复验范围

33cbdc3eb4f。上一版 d7b5528b288 的 q10 未走 CBO，此后 UNNEST、MARK、双侧预聚合、
连接估算、阶段选择和窗口裁列共同改变输入、选胜及规划工作。1344 项集成已完成，未衡量同版
规划、查询及内存。沿用同版小语料协议和阈值，一次测完固定的 11 例，保留标量、嵌套与连接对照，
不再逐项重测。冻结源码、设置、驱动与二进制，独占私有夹具，双窗 ABBA，核对 q10 的原生计时字段、
结果及物理计划。仅据同版开关判断预警，不用跨版本耗时差重开复制优化。

### #9 表函数准入后同版结果

[616 条原始计时](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_s0_33cbdc3.csv)，含预热的 704 组结果通过。
Linux reldebug，2 线程、1 GB，最高采样 59°C。源码摘要与 93fda4b 的集成复验一致，
前后驱动、夹具定义和二进制指纹一致。shell SHA256 为
`728f6a1bf9edde7f5c339c29b36f81c4540f514f399498397f249b150871e622`，库为
`2f851b165fd8fca1673c4484fb7b39eacb945e5ef6bd4c76c7a9bb2b6898f53c`。
所有 A 样本均有独立 optimizer 计时，所有 B 样本均无，规划按上文协议合计。q10 的 B 计划在
UNNEST 过滤与聚合之间多一层投影，结合两档固定执行证据，现计入开发 CBO 覆盖。

| 查询 | 规划 ms 原生 → CBO | 查询 ms 原生 → CBO |
|---|---:|---:|
| q01 | 0.091 → 0.348 | 0.148 → 0.408 |
| q02 | 0.331 → 3.088 | 0.957 → 3.772 |
| q03 | 0.729 → 46.662 | 2.386 → 48.436 |
| q04 | 0.586 → 58.438 | 2.752 → 60.176 |
| q05 | 0.318 → 3.284 | 0.817 → 3.889 |
| q06 | 0.361 → 2.648 | 1.380 → 3.773 |
| q07 | 0.193 → 2.120 | 1.078 → 3.073 |
| q08 | 0.656 → 8.335 | 1.657 → 9.318 |
| q09 | 0.247 → 0.502 | 0.311 → 0.569 |
| q10 | 0.449 → 3.131 | 0.742 → 3.515 |
| q11 | 0.642 → 120.527 | 2.419 → 122.599 |

规划 9 例越门，q01、q09 除外。查询 8 例越门，另有 q07 差 1.995 ms，接近 2 ms 门。
q04、q11 缓冲池峰值中位数分别从 5276192 增至 7926856 B、9492408 增至 14724432 B。
临时目录峰值均为零，未测 RSS。q11 固定连接顺序，原生使用完美哈希聚合，CBO 使用普通哈希聚合。

用同一夹具的只读副本单独开启 DEBUG 计数，每个组合一次 EXPLAIN。前两次日志接收器配置
失败，不计入结果。成功批只在切换内存日志时允许 CLI 提示，执行前恢复 warnings_as_errors。
q11 默认可选工作 300000 用尽，466 组、533 表达式、8 上下文。只禁用部分聚合后工作 70450，
94 组、318 表达式、94 上下文，恢复完美哈希。将总预算缩小到 37500 仍耗尽且只有 8 个上下文。
q04 开关部分聚合为 97087 和 21949，均未耗尽。q03 两态均为 79033，均走完美哈希。

固定连接顺序时 grouped_graph 的 JOIN_ORDER 条件阻止已有的阶段定价，部分聚合仍可扩大 Memo。
只验证该阶段条件，保持原预算、规则开关和成本不变。要求两种剪枝下末阶段完成定价、固定执行结果正确、
q11 恢复低内存计划，回核 q03、q04 和大重复连接。若工作量无改善或影响原有语义则撤回。

### #9 固定连接顺序下的分组定价

ef696c8ecf5 加本次修改。默认策略中多表内连接上的分组仅在连接换序开启时预留末阶段定价，
漏掉了部分聚合也能扩大 Memo 的情况。沿用现有探索上限及禁止继续变换的末阶段，
只要换序或部分聚合之一启用就保留定价。未启用被禁用的规则，未改显式策略、总预算或成本。
q11 原设置的 DEBUG 对照显示可选工作 300000 → 74338，组 466 → 118，表达式 533 → 356，
上下文 8 → 114，恢复完美哈希聚合。两种剪枝均验证末阶段完成、胜者优于初始方案、工作计量和固定执行。
大重复连接、分组定价和内存、阶段策略、过滤恢复、双侧预聚合、聚合复用、Q16 与连接图共 13 项通过，
零跳过。Linux reldebug 串行构建和测试最高采样 79°C。

[修改前后交错数据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_fixed_join_pricing.csv)沿用 S0 原夹具、设置与独立结果校验，
两个二进制均启用开发 CBO。A 为上节原 shell，B SHA256 为
`1d50ee317f529ddd9e3de7b1d7ae695c3422d5d41c246b5b54f7b139373db9e9`。
前后校验源码、驱动与两个二进制一致。ABBA、BAAB，每次预热 1 次再测 7 次，192 组结果通过，
168 条计时，最高采样 66°C。噪声带沿用规范输入统计复用对照的三倍噪声口径。

| 查询 | 规划 ms A → B | 噪声带 | 查询 ms A → B | 噪声带 |
|---|---:|---:|---:|---:|
| q03 | 46.627 → 46.776 | 3.193 | 48.321 → 48.477 | 3.462 |
| q04 | 58.239 → 58.658 | 4.099 | 60.114 → 60.413 | 4.275 |
| q11 | 119.698 → 51.926 | 4.191 | 121.709 → 53.674 | 4.391 |

q11 缓冲池峰值中位数 14724432 → 9492408 B，与原生对照相同。q03、q04 分别维持 9532296、
7926856 B，临时目录均为零。关闭该预算耗尽反例。#9 原生规划差距及 q04 内存预警仍保留，
本轮不扩充阶段策略。此前 1344 项集成基于修改前版本。

### #9 提交版 SQL 配置复核范围

e6aaadc5671。上轮工作区 [cbo] 未覆盖禁止优化与警告升级，窗口、CTE、扫描与 TopKey 等 SQL
包含计划断言，普通执行通过不能说明配置切换后的结果和开关边界。近期定向只检查了两份窗口 SQL 的警告。
用 git ls-files 冻结 43 份已提交 test/optimizer/cbo SQL，分别按 warnings_as_errors 和
disable_optimizer 跑一次，核对选择、跳过及失败分类，不重复编译测试和默认批次。单 worker、
最多两线程、温控、无重试，校验输入及二进制摘要。工作区二进制不能代替独立提交树。

### #9 优化器配置与求值域

两份配置的实际选择均与 43 个路径逐一相同，无跳过。warnings_as_errors 首轮 43 通过，
disable_optimizer 首轮 38 通过、5 失败。Planner::Optimize 对 EXPLAIN 保留原生优化，
CostBasedOptimizer::ShouldOptimize 在 debug_disable_optimizer 下拒绝 CBO。非 EXPLAIN
只做必需降层，不能要求可选过滤下推和裁列。复用 parquet_bound_schema.test 保存并恢复会话设置的写法。

- recursive_key_fallback 的 ANTI 与 SEMI、shared_ranking_window 的同序值和
  shared_selective_join 的大小输入及不同过滤条件，在指定 CBO 模式下核对原计划。
  保留调用方配置验证结果。首轮修订暴露后者的不同过滤条件也会由原生共享，一并归入计划对照。
- native_window_rewrites 在零预算和常规预算下保留裁列、有效错误和序列计数断言，
  新增关闭优化时未用 ntile(0) 也抛错的对照。volatile_filter_join 保留原下推及单项禁用断言，
  增加整体禁用时 SEMI 和 ANTI 各调用两次且各返回一行的验证。

未改生产逻辑、配置文件或跳过清单。修订前所有 query 块含预期值按多重集核对均保留。
禁用配置定向 4 份通过后修正剩余 1 份并通过，默认及警告升级各 5 份通过，均零跳过。
原 38 份、配置及运行文件摘要未变。合并证据覆盖两配置各 43 份，不把定向复验写作同轮全绿。
提交版矩阵与当前源码的映射沿用[内置调用点与扩展入口复核](gporca_alignment_a5_family_audit.md#内置调用点与扩展入口复核)，
核对后仍为 68 个物理分派、65 个内置调用、55 个物理文件和 40 条默认表达式规则。

### #10 独立提交树构建与配置复核范围

f7b7b0fd8ac 与远端一致，树 f80497e9d73ca324b80c3adc2e10202fb704ada3。原工作区含 7 份未提交
生产源码、4 份已修改测试、5 份未跟踪测试及文档差异。工作区 1344 项还早于固定连接定价和配置修订，
不能证明提交版 Catalog、存储、重绑定与 CBO 组合可用。固定连接、Q16 等 13 项和 43 份 SQL 配置
定向已完成。仅在独立构建通过后按实际清单做一次提交版 [cbo] 验收，另核对两种配置的提交版 SQL。
不把工作区本地输入补入干净树，不同时扩大到全库、性能或 sanitizer。

使用临时索引读取指定树，导出到仓库外，逐个核对 33692 个文件的 Git blob、执行位及符号链接。
独立 Ninja RelWithDebInfo、C++17，沿用 RocksDB 目标的 C++20 要求。传入提交哈希和按仓库公式
计算的版本。编译数据库未引用原工作区。shell、test_loadable_extension、duckdb_tests_loadable_extension、
rocksdb_loadable_extension 共 1165 步。串行、两颗逻辑 CPU、沿用热保护与独立临时目录。

### #11 提交树来源与构建清单

本地 YihuDB 父仓库前后均为 af834b1187d219fbdaffe86ffe7f35c1d03c6a23，optimizer 和 COPYRIGHT
工作区无差异。[A0 清单](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a0_reference_v1.json)的 73 项 SHA256
全部一致。父仓库 COPYRIGHT 与[保存件](acceptance/artifacts/gporca_linux/README.md)一致，完整许可保存件
校验一致，当前 optimizer 子树内未发现 NOTICE 文件。仅确认此本地参考身份，未确定上游发行版身份。

f7b7b0fd8ac 的 CBO 目录含 24 个 cpp、23 个 hpp，生产 unity 单元按实际 include 路径与 24 个 cpp
逐项相等，20 个 cbo*.cpp 均在测试 unity 单元内。编译命令中 CBO 核心及测试单元为 C++17，
RocksDB 的 rocks_scan.cpp 为 C++20。CBO 源码、头及测试直接检索 gpopt、gpos、naucrates、
xerces 和 GPORCA 无命中。完整传递依赖、链接和运行仍须核对独立产物。
[打包历史验证](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/p4/package_license_delivery_v2/result.json)中的 scripts/package_build.py
摘要与本提交不同，构建结束后复验现有打包测试。以上不替代发行包和目标平台审查。

### #10、#11 独立提交树 Linux 验收（2026-12-23）

[构建、运行文件及各批摘要](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_clean_f7b7b0f.json)对应 f7b7b0fd8ac。
CMake 3.29.9、GCC 13.3.0、Ninja -j1，四个目标均成功。构建前后、CBO 验收后、配置和打包检查后
均按 Git 树逐个核对 33692 份文件。构建最高采样 83°C，未触发热中止。171 条编译警告中第三方
163 条、RocksDB 扩展 6 条、shell 1 条、C 编译器收到 -frtti 1 条，未见 CBO 路径警告。

- 1299 个编译用例与 43 份 SQL 共 1342 项通过，0 失败、0 跳过。14 批实际选择的并集与冻结清单
  逐项相等，最高采样 76°C。与 93fda4b 工作区清单的差集恰为两份未跟踪的聚合内存 SQL。
  独立 shell 与三个扩展摘要前后相同。使用导出树内脚本、独立数据库临时目录和独立测试包。
- 43 份提交版 SQL 在 warnings_as_errors 和 disable_optimizer 下各 43 通过、0 跳过。
  计划和副作用断言的生效范围沿用[配置复核](#9-优化器配置与求值域)。
- Ninja -t deps 确认 CBO unity 对象依赖有效，1078 条含全部 23 个 CBO 头。
  摘要将导出根替换成 $ROOT 后排序并以换行连接。依赖中未发现 gpopt、gpos、naucrates、
  gporca、xerces 或 yihudb/optimizer。readelf -d 检查 shell、libduckdb 和三个扩展，
  NEEDED 仅含系统运行库，也未引用原构建目录。
- scripts/test_package_build_licenses.py、scripts/ci/test_package_release_artifact.py 和
  scripts/ci/test_package_release_licenses.py 分别通过 2、7、1 项，含五种归档类型。
  scripts/package_release_artifact.sh 语法检查通过。测试使用打包夹具，未发布实际产品包。

该提交的独立 Linux 构建及 CBO 集成门通过。默认全库及其他配置、目标平台、成本与资源、
矩阵剩余语义、旧路径退出和整体审查仍按原门验收。未变更默认入口。

### #9 独立树 Linux 全库选择范围（2026-12-23）

f7b7b0fd8ac。独立 CBO 1342 项和两种配置已通过，但全库还要验证共用 Planner、优化规则、
原生物理构造、Catalog 和事务在默认入口、扩展回调及并发角色下的组合。旧工作区 11791 项
早于框架迁移，含未提交线程设置及 Catalog 改动，缺少本次 RocksDB、SelfEvol 与新增测试。
提交树默认构建补齐 86 步，文件身份复核通过。独立 test/run 枚举默认 12222 项，全部包含在
星号选择 13404 项中，无同名重复。只执行一次完整星号选择，避免另跑整套默认快测和 CBO。
沿用单 worker、启动线程 2、两颗逻辑 CPU、无重试、温控及私有 HOME 与临时目录，
不拆分并发用例内部角色。核对实际总数、失败、跳过、源码及运行文件摘要。该轮使用
RelWithDebInfo，单列 Release、断言、配置、向量与目标平台。原失败不改写，后续只复验受影响项。

### #9 独立树 Linux 全库结果（2026-12-23）

[原始选集摘要和失败清单](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_star_f7b7b0f.json)。
f7b7b0fd8ac，13404 项中 12985 通过、32 失败（17 在默认选集）、387 跳过，另有
24 项部分跳过。7477 秒，峰值 85°C，无热中止，前后 33692 个跟踪文件及 34 项运行清单
摘要核对通过。全库门未通过。扩展缺失等跳过项不作覆盖证明。

按失败位置分流，20 项 RocksDB C++ 与 1 项 RocksDB DDL 单列，保留产品风险。
其余 11 项中重复扫描的运行时过滤器在插入时被合并，优先修复。聚合内存、Delim 翻转、
四项优化器计划、CTE 运行时依赖、线程重置、SQL 导出及函数目录分别核对断言与改动来源。
只对确认属于本专项的缺陷做修复和受影响项复验，不因本轮失败重复全库。

### #9 运行时扫描过滤器出现身份（2026-12-23）

全库 filter_pushdown_existing_filters.cpp:699 期望 7 个合取项，实际 6 个。
864622d882c 的 PushFilter 早期去重只比较包装表达式，相同 DynamicFilterData 的两次
出现会在 Finalize 检查之前丢失一次。现在沿用 Finalize 的内部过滤函数检查，深入可选包装
的绑定谓词，保留运行时出现身份。静态提示仍在插入时去重。
独立 f7b7b0fd8ac 仅替换 src/planner/table_filter_set.cpp，复核 33692 文件后增量构建。
[filter_pushdown]、[scan_optional_hint_idempotence]、[cbo_scan_filter_fixedpoint]
合计 30 通过，0 跳过，确认原失败、静态重复和范围析取收敛三个用例均入选。原全库结果保留。

### #9 AVG 函数签名与导出（2026-12-23）

独立树查询 duckdb_functions() 的 col0 仅命中整数、十进制 AVG 两个终结函数。
运行时签名优先于 functions.json 的说明，改用 AddParameter 注册同名参数。
d2b8cc46c0c 引入整数精度保护后，单独 AVG 和混合聚合的 SQL 导出均须限定
system.main.__internal_integer_avg_finalize，另用 DOUBLE 保留除法限定名断言。
沿用上次独立树，增量替换 arithmetic.cpp 和 rewrite_qualification.test 后复核文件并构建，
rewrite_qualification、duckdb_functions.test_slow、avg_rewrite_precision、
avg_rewrite_profitability 共 4 项通过，0 跳过。

跨专项证据保留。ac1e33750ac 使 ArenaAllocator::Reset 计入保留的头块，
test_radix_ht_sink.cpp:665 在扩大聚合状态前取宽行基线，缩窄后总量包含保留容量，
两次差值不能单独证明元组缓存失效。3dbca3b5c61 将含 NULL 的 IN 保留为残余谓词，
finite_filter_range_cardinality.test:25 的可选扫描提示估计 5000，残余过滤后 1000，
原断言要求扫描层 1000。两项均未改动断言，保留产品门失败。

### #6、#9 关联 VALUES 的输入统计（2026-12-23）

3716321ec8c 支持按输入行展开 VALUES 后，原生连接排序仍将表达式扫描当作独立叶子，
未传入 Delim 生产者的键统计。test_api.cpp:1007 原查询的 Delim Get 估计 0，
右侧乘积估计 1。现在对非 Dummy 的单输入沿用子优化器，向 ExtractExpressionGetStats
交付已初始化的输入统计，仍从原接口取得估计和上界。相同 SQL 去重键估计 3，乘积 12，
每键两行的对照乘积 24。估计未精确覆盖 NULL 组，未作为实际行数保证。
独立树叠加 relation_manager.cpp，原 API 翻转及执行 16 行断言、lateral_values、
lateral_null_propagation_shortcut 与 CBO 三组 VALUES 测试共 9 项通过，0 跳过。

### #6、#9 投影宽度与剩余计划差异（2026-12-23）

d97458d62c8 已给 ASCII lower 提供字节长度上界。projection_placement.test 现在要求
该表达式进入低基数维表侧，另用无宽度统计回调的 reverse 保留未知宽度禁止下推断言。
在上次独立树仅更新此 SQL，整份测试通过，0 跳过。

其余原始计划证据分开处理。CTE sibling dependencies 的 dates 实际读取 10000 行，
与未发布分支相符，但 6b40b081385c 新增 table_scan.profile.* 超出原正则白名单。
zonemaps 的跨列 OR 保留在 Filter，扫描层另有来自连接键的 1 至 5 范围约束。
外部 ROLLUP 的 EXPORT_STATE 位于 Join 之上，连接估计 6953411 对 10000000 输入，
低于原生部分聚合的 0.7 保留率门槛。后两项保留来源核查，不扩大正则或调低门槛。

### #6 嵌套投影的 UNNEST 裁列（2026-12-23）

[原计划与未读表达式错误](gporca_alignment_a5_family_audit.md#嵌套投影的-unnest-输出与求值)
已修复，10 项定向验证通过。四份裁列原例剩余 CTE、嵌套字段和 DISTINCT ON。

### #6 四份裁列原例关闭（2026-12-23）

[多读取端、字段和有序聚合](gporca_alignment_a5_family_audit.md#多读取端字段和有序聚合裁列)
三份剩余原文件在开发 CBO 下通过，含相邻回归去重 56 项。与上一批 UNNEST 合并关闭
第 39–41 项中的四份原例。duplicate_insensitive 第 92 行和 #4 共享准入仍独立跟踪。

### #6 普通 MARK 右侧的重复不敏感性（2026-12-23）

开发 CBO 的 join_elimination_duplicate_insensitive.test:92 在输入准备时仍是 MARK，
Memo 转 SEMI 后仍读取 a。默认入口新增投影 MARK 用例也保留了无用的 mark_repeats。
普通 MARK 右侧重复同一行不改变匹配或 NULL 的存在性。JoinElimination 将这一性质
传给右输入，沿用列引用、易变性、子树副作用和算子边界检查。排除带 mark_types 或
重复消除键的情形，SINGLE 仍需唯一性证明。未提前强制 MARK 转换。

沿用独立增量树，默认 SQL 与 CBO 定向标签 15 项通过。新增投影 MARK 校验匹配、
NULL、内侧被读时保留及 nextval 三次。头文件注释同步后核对 Ninja 依赖、编译命令、
两个优化器 unity 对象均重新生成且晚于头文件，补验 5 项通过（含重复），各批零跳过，
最高采样 80°C。开发 CBO 原文件第 92 行及其结果已通过，第 257 行相关 NOT EXISTS
仍保留 ANTI 下的 LEFT。Delim 局部候选回收仅允许移除本地 Delim 扫描，
外部输入仍须逐一捕获，未放松该约束。第 257 行及其后续断言保留。

### #6 去相关 EXISTS 右侧连接消除（2026-12-23）

修正上一节对第 257 行的归因。默认绑定流程 DelimJoinCTERewriter 在进入 Memo 前
已将该例改为比较连接，清除 duplicate_eliminated_columns，mark_types 仍记录相关键。
沿用过滤 MARK 和 ExistenceDomainUse 的边界，只有无未决去重列且条件数等于相关键数时，
才把这类 MARK 识别为 EXISTS。额外量词比较、SINGLE、易变条件与实际读列保留原检查。
未改 Delim 候选捕获。新增投影 EXISTS 计划和带 NULL 的相关 IN 结果对照。

独立增量树核对 33692 文件，两份优化器 unity 对象均重新编译，最高采样 81°C。
原生 SQL 和 CBO 相邻标签 10 项通过，零跳过。开发 CBO 300000 原文件第 257 行及
后续结果通过，推进至第 1271 行。该处已知为真的 OR 分支尚未由统计消去，
SINGLE 输出仍被引用。唯一性证明和未读输出均须成立，保留原门。

### #6 第 39 至 41 项原例复盘（2026-12-23）

[重复不敏感连接消除](gporca_alignment_a5_family_audit.md#第-39-至-41-项重复不敏感连接消除)
第 1271 行已通过，原文件及相邻检查合计 12 项通过。第 39 至 46 项联合复核表中
第 39–41 项列出的五份原文件均取得开发 CBO 整份通过记录，分批验证。
此次解决原生规则与 Memo 前处理的衔接，未变更搜索策略、成本系数及默认入口。
其余聚合、共享和产品验收仍按原门执行。

### #5/#6 第 35 项等价键估算（2026-12-23）

[等价键估算复核](gporca_alignment_a5_family_audit.md#第-35-项等价键估算复核2026-12-23)
已消除当前复现的百倍低估，第 508 行计划及结果对照通过。到此停止扩展等价推导。
第 75 行、投影融合和其余聚合覆盖仍按原验收条件推进。

### #5/#9 第 35 项受控对照（2026-12-23）

[单键选胜和投影原例复核](gporca_alignment_a5_family_audit.md#第-35-项单键选胜和投影原例复核2026-12-23)
确认第 75、84 行存在额外哈希聚合开销，保留第 66 行正例。三例规划增量均高于执行差额，
列入既有 #9 同版复验。末尾投影原例独立通过，#6 仍须验证真正位于聚合与连接之间的投影。

### #6 第 35 项聚合输入投影链（2026-12-23）

[投影链候选及回放](gporca_alignment_a5_family_audit.md#第-35-项聚合输入投影链2026-12-23)
单侧、双侧均通过，关闭该入口缺口。第 75、84 行的 #5 选胜和 #9 规划开销继续按三例对照验收。

### #5 第 35 项单键选胜（2026-12-23）

[哈希建表与连接键定价](gporca_alignment_a5_family_audit.md#第-35-项哈希建表与连接键定价2026-12-23)
已通过第 66、75、84 行，关闭这组误选。第 324 行和 throwing_argument 第 39 行
计划断言仍开放。#9 保留三例物理规划开销，先核对重复候选工作和实际收益，再决定是否扩展。

### #6 第 35 项剩余断言与 #9 单轮验证边界（2026-12-23）

05811d5913c 的第 324 行在同一输入上比较启停下推的双向 EXCEPT ALL 已通过，
失败点是五个聚合按五列分组的 combine_aggr 计划断言。独立诊断消耗 36533 工作量，
低于 300000 预算。throwing_argument 的异常 CAST 结果和禁止下推断言已通过，
第 39 行失败的是安全 TRY_CAST 要求下推的正例，其后的结果断言未在该次执行中验证。
保留两处原断言和 #6 缺口。规则被调用不能证明候选已生成。待核对两者的候选生成与定价，
仅有形状差异不再触发成本调参。

#9 固定第 66、75、84 行。单独关闭 filter_pushdown 的诊断中，工作量分别由
117232、78037、91211 降至 93380、62042、71778，表达式数仍为 502、440、502，
上下文数仍为 158、132、158。组数发生变化，计数相同也不能证明候选等价。
禁用规则仅供归因，不作为产品方案或时间收益证据。

只验证一条路线。复用 FilterRegionCheck 和 NativeFilterProperties，检查局部区域
没有可改写节点且边界没有可上拉谓词时能否在复制前退出。保留未知、带谓词、预算恢复
及原 Q16 控制。按原三例同口径复测规划时间、工作量与选胜，若收益不明确或存在语义、
恢复、资源回归则撤出试验。结束后回到 #6 覆盖矩阵，不沿下一层热点扩展。

### #9 无谓词区域提前退出试验结束（2026-12-23）

在 05811d5913c 的独立增量树上复用组输出布局和保证谓词收集器，在复制前排除无谓词
且自身无法生成谓词的一元区域。对带谓词的投影链保留规则入口。过滤局部性、单工作单位
属性恢复及原预算 Q16 两种剪枝等共 31 项通过，零跳过。核对头文件关联的 4 个 C++17
对象及命令，串行构建最高采样 80°C。

沿用第 35 项三例、两线程和预算 300000，同进程交替启停聚合下推，七轮去首轮取中位数。
工作量取独立调试日志，物理规划时间取未开调试日志的 JSON，单位 ms。

| 原行 | 工作量前后 | 物理规划前后 | 关闭下推对照前后 |
|---|---|---|---|
| 66 | 117232 → 113815 | 77.441 → 77.302 | 14.754 → 15.002 |
| 75 | 78037 → 76078 | 47.793 → 47.734 | 11.221 → 11.354 |
| 84 | 91211 → 88895 | 55.773 → 55.757 | 11.487 → 11.291 |

三例组、表达式、上下文数量和峰值内存未变，仍只有第 66 行选中 combine_aggr。
工作量降低约 2.5%–2.9%，时间变化均小于对应对照的波动幅度，未证实收益。
已撤出全部四份试验改动，原工作区差异逐字节一致。本路线关闭，不继续追逐过滤热点。
#9 总体性能门仍开放。下一步回到 #6，核对剩余两处计划断言对应的可执行候选。

### #6 第 35 项绑定准入修复（2026-12-23）

[类型绑定与候选复核](gporca_alignment_a5_family_audit.md#第-35-项类型绑定与可执行候选2026-12-23)
已关闭第 324 行，确认安全 TRY_CAST 存在可执行下推候选，异常 CAST 仍被阻止。
保留第 39 行选胜差异与第 380 行 ROLLUP 计划缺口。后者随既有分组集覆盖复核，
前者在有执行退化证据时再调查成本。两份开发配置 SQL 均未整份通过。

### #6 第 35 项分组集入口复核（2026-12-23）

[单侧分组集下推](gporca_alignment_a5_family_audit.md#第-35-项单侧下推与分组集2026-12-23)
已补齐第 380 行的候选生成和定价。与第 39 行相同，保留开发配置原计划断言差异及
#5/#9 选胜复核，只有实际退化证据才触发新的成本优化。转入第 42 项独立开关复核。

### #6 第 42 项开关复核结束（2026-12-23）

[独立切换重复分组消除](gporca_alignment_a5_family_audit.md#第-42-项独立开关复核2026-12-23)
已覆盖 Memo 键宽、NULL、重复键、分组集和开发配置原文件。第 43 至 46 项沿用联合复核，
跨分区布局与共享资源分别随 #8、#4 验收。继续核对第 47 至 65 项剩余入口与副作用。

### #6 第 47 至 51 项复核（2026-12-23）

[独立开关与候选](gporca_alignment_a5_family_audit.md#第-47-至-51-项独立开关与候选2026-12-23)
已确认四行 LIMIT 候选存在，保留两份原计划差异。继续核对统计传播、窗口变换与后续裁列。

### #6 末段入口复核结束（2026-12-23）

[第 52 至 65 项](gporca_alignment_a5_family_audit.md#第-52-至-65-项复核2026-12-23)
已核对执行阶段和窗口改写后的聚合及裁列。结束按调用位置逐项检查。后续按已知差异
复核 #6 共享表达式、公共子计划和物理入口边界，#8 仍须证明全域候选、剪枝及布局。

### #6、#9 ASOF 计算键和失败恢复（2026-12-23）

[两种 ASOF 实现与固定根恢复](gporca_alignment_a5_family_audit.md#asof-计算键及固定执行恢复2026-12-23)
已接安全计算键，修复排序 ASOF 固定执行复用已消费分区的问题。共享窗口及过滤连接已有
[受控共享证据](gporca_alignment_a5_family_audit.md#重复过滤连接与多表出现位置)，
不扩大未证明安全的行号并列选择，不重调既有规模门槛。共享资源准入仍交 #4、#9。

### #6 IEJoin 固定根重放（2026-12-23）

[二次执行越界已修复](gporca_alignment_a5_family_audit.md#iejoin-固定根重放2026-12-23)。
结束这轮连接重放排查，强制 CBO 的计划差异并入 #9。下一步集中 #8 的小空间联合验收。

### #8 搜索顺序、统计与剪枝（2026-12-23）

[前缀统计与胜者反转](gporca_alignment_a6_late_binding_barrier_resume.md#前缀统计与胜者反转2026-12-23)
已对照两棵树的独立定价验证八种组合。该子项收口。Task 9 仍需对照算子族覆盖矩阵，
区分具备完整候选与布局证据的行及尚缺证据的行。

### #8 成本图布局核对（2026-12-23）

[成本图与输出布局](gporca_alignment_a6_late_binding_barrier_resume.md#成本图与输出布局2026-12-23)
补齐组映射及落选记录的类型检查。聚合、连接和异型投影定向通过。其余算子族优先复用
已有选择测试核对候选及布局，避免重复展开逐调用审计。

### #8 受控搜索对照关闭（2026-12-23）

[联合验收](gporca_alignment_a6_late_binding_barrier_resume.md#受控搜索联合验收2026-12-23)
19 项通过。结束按算子族扩展成本图测试。#4 留出共享仍缺执行器可兑现的回退上界，
保持原资源拒绝。下一步按 #6、#9 已知功能和执行风险处理，不重跑留出调参。

### #9 三项默认路径计划断言（2026-12-23）

复用原全库失败 SQL 和原始日志，逐层核对生产代码。cte_runtime_filter_sibling_dependencies
的两个未发布分支按 PhysicalTableScan::GetMetrics 和 Report 仅补入已知线程指标名，
仍要求 dates 读 10000 行。发布分支仍须有完整 OR 和 4000–9999 行。
finite_filter_range_cardinality 的可选 IN 提示保留扫描估计 5000，含 NULL 的残余过滤后
估计 1000，实际 714 行，避免重复扣减。zonemaps 保留单表跨列 OR 无扫描过滤对照，
连接时要求 OR 位于残余表达式，另验统计传播从 t1 推得 t2 的 1–5 闭区间和结果 90 行。

risk9.pySAE8 在 unified8 增量树上校验 33692 个文件，原三份完整测试和 nullable_in_scan_hint、
cte_runtime_filter_effects、cte_runtime_filter_modes 默认配置 6 项通过，零跳过。
未改生产行为，原始全库失败记录保留。聚合内存、外部部分聚合、线程重置仍单列。

### #9 聚合重置内存（2026-12-23）

原 test_radix_ht_sink.cpp:665 比较 5509120 与 3411968 字节，宽行基线取在状态增长之前。
GroupedAggregateHashTable::GetSizeInBytes 合计元组块、指针表和 arena，ResetForNewIteration
允许保留指针表，ArenaAllocator::Reset 保留头块。复用原用例，在扣除各自 arena 后比较
其余分配总量，验证增长前后差值、重置保留量为正且不超过增长后容量、窄行 NULL 负载
未继续增长。仍检查等行数、重分区及移交后再写入。未改内存记账。
rad9.9RC6W0 校验 33692 文件，单任务重建，原失败用例 1 项通过，零跳过，最高 76°C。

### #9 外部部分聚合与扫描域（2026-12-23）

复用原 partial_aggregate_pushdown_exported_state_external.test_slow 的连接键，
domain9.jPkvhT 在两线程以 1000 万行事实表和 200 万行维表复现。两边整数范围
均为 [0,1999999]，stats(k) 的 approx_unique 分别是 2876286 和 2000000。
GetDistinctCountFromStats 在已有 HLL 时未检查离散域，连接估计 6953411 低于
原生 70% 保留率门槛。复用 NumericStatsDistinctCount 和分组可空边界，仅在离散
范围小于估计时收紧，可能有 NULL 则保留一组。保持 HLL 来源、稀疏估计和无范围回退。
不改存储统计、连接选择门槛或原 SQL。

新增 scan_ndv_bound 在 [-4,5] 核对 3 保持、15 收至 10。首轮 ndv9.0McFGp 的
cbo_group_key_bound 暴露未保留 NULL 组，修正后原断言未改。ndvbound.hMb25P 校验
33692 文件，关系统计、CBO 统计、四份域估算 SQL 和外部聚合原例 184 通过，零跳过，
峰值 81°C。原例验证 EXPORT_STATE 位置、300MB 与 64MB 下开关下推的聚合结果。
domainfixed.ewhGH4 原键分布与 HLL 不变，连接估计 10000000。相邻分组、半反连接、
选择性聚合和成本图 8 通过，partial_aggregate_pushdown_exported_state_star_join.test
因缺 tpcds 跳过，保留待验。

reset9.giGDM4 在两核亲和及单 worker 下去掉启动覆盖，独立树原 reset_threads.test
通过。原全库 --max-threads 2 将初值设为 2，而 RESET 恢复机器默认 20。保留该配置
差异和工作区已有修改。原全库 11 个非 RocksDB 失败中 10 个已有修复及定向复验，
线程项仅完成归因。未重跑全库，21 个存储相关失败仍按独立树记录。

### #9 TPC-DS 补验及 S0 复验范围（2026-12-23）

star9.ukdYul 从 ndvbound.hMb25P 校验树单独串行构建 tpcds_loadable_extension，
SHA256 ee7bb7046058987af456c3dbd116c16cfd928eba787481f4524490222f3c18c1。
临时接入本地扩展仓库，原 partial_aggregate_pushdown_exported_state_star_join.test
通过，零跳过，最高 66°C，测试后撤下链接。覆盖两个连接间的 EXPORT_STATE、关闭下推的
反例和 1、8 线程设置下的双向 EXCEPT ALL，进程亲和限两核。关闭本次 NDV 相邻跳过。

上次 11 例同版对照早于分组阶段修正、聚合与窗口裁列、计算连接键、扫描域估计。
定向计划与结果不能证明这些改动叠加后的产品开销。对当前独立增量树统一重测一次 S0，
沿用 33cbdc3 的样本、结果校验、双窗 ABBA、噪声及门槛。私有夹具、校验源码与二进制，
只看同版开关差异，定位剩余资源和时间预警，不据跨版本时间重开复制试验。

### #9 扫描域修正后的同版结果（2026-12-23）

s0ndv.ciiNFH，f7b7b0f 独立增量树叠加至 e0b5ded 的专项改动，未纳入并行存储变更。
前后校验 33692 文件，manifest.raw SHA256 d5994ccbd2d5f573fd6196e798005f85adfea96bfe2ed52564da7da78b07be60，
shell b06e35921c616b198a33565319ecc35cb39f90a61657d934376503265bdcf30b，
库 d05e6041c93df6b9d7c9defd7de0ec6da5e258f6ad39a46f0b2911bf9f2cf8cc。
原 cases.json、fixture.sql、run_baseline.py 与 33cbdc3 相同，配对驱动只换 shell 路径。
Linux RelWithDebInfo、2 线程、1 GB，最高采样 62°C。704 组结果通过，
[616 条正式样本](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_s0_e0b5ded.csv)的 A 均有独立 optimizer
计时，B 均无。按原协议合计，单位 ms。未计独立 CLI 延迟及 RSS。

| 查询 | 规划 A → B | 查询 A → B | 越门 |
| --- | --- | --- | --- |
| q01 | 0.089 → 0.352 | 0.144 → 0.416 | 无 |
| q02 | 0.251 → 2.296 | 0.718 → 2.787 | 规划、查询 |
| q03 | 0.736 → 47.497 | 2.358 → 49.210 | 规划、查询 |
| q04 | 0.587 → 61.432 | 2.707 → 63.313 | 规划、查询、缓冲池 |
| q05 | 0.330 → 3.499 | 0.836 → 4.126 | 噪声过大 |
| q06 | 0.363 → 2.667 | 1.402 → 3.792 | 规划、查询 |
| q07 | 0.209 → 2.170 | 1.118 → 3.101 | 规划 |
| q08 | 0.629 → 8.346 | 1.634 → 9.331 | 规划、查询 |
| q09 | 0.253 → 0.528 | 0.317 → 0.601 | 无 |
| q10 | 0.203 → 1.366 | 0.340 → 1.535 | 规划 |
| q11 | 0.643 → 46.333 | 2.457 → 48.129 | 规划、查询 |

q05 规划及查询噪声门分别为 3.982 和 10.554 ms，不作改善结论。临时目录中位峰值均为零。
q11 两侧缓冲池中位峰值均为 9492408 B。q04 为 5276192 → 7926856 B，原生在连接后
完美哈希，CBO 先做完美哈希导出状态再连接，最后以普通哈希合并 10 组。规划预警未关闭。
下一步核对合并层能否复用既有完美哈希资格与状态处理，保留不可组合及无界键的拒绝。

### #5、#9 定长状态合并的完美哈希（2026-12-23）

q04 的 combine_aggr 自身没有状态类型回调。CanUsePerfectHashAggregate 复用溢写已有的
TryGetCombinedStateSerializer 识别绑定和底层状态。只接受固定字段，无自定义导入导出、
不透明 arena 或析构需求，沿用相同键域、位数、DISTINCT、组合回调和分组集检查。
原生生成、CBO 候选定价、固定构造共用此判断。未调预算、准入下限或成本系数。

denseprobe.a5bI8d 复用持久化夹具，5、6、8、1024 MiB 的 q04 均通过独立 oracle，
两层完美哈希，临时目录峰值 0。缓冲池峰值依次为 5076040、5305416、5305416、5305416 B。
最后一档相对上轮 CBO 减少 2621440 B。dp2.or1JOH 在同一新二进制上固定 CBO，
A 禁用部分聚合、B 开启。每例 ABBA 预热一轮再三轮，每侧六次，全部结果逐行排序比较，
48 个正式 profile 仅 B 有 combine_aggr。中位数如下，时间单位 ms。

| SQL | 执行 CPU A → B | 总时间 A → B | 峰值缓冲 B |
| --- | --- | --- | --- |
| partial_aggregate_pushdown.test:66 | 1.973 → 0.770 | 18.515 → 70.914 | 7427144 |
| 同文件 75 | 0.651 → 0.559 | 12.776 → 48.322 | 4781128 |
| 同文件 84 | 0.655 → 0.566 | 12.984 → 56.939 | 4792864 |
| q04 | 2.488 → 1.324 | 15.379 → 63.964 | 5305416 |

q04 同版比直接聚合多 29224 B，低于缓冲预警门。75、84 开发配置再次偏离原生计划否定
断言，保留差异。执行 CPU 对照不代表端到端改善，规划仍阻断。此次关闭合并层内存差距。

原测试假设只允许一层完美哈希。局部哈希候选的可行性不足以证明整树入选，
改用相同键与行数的存储字符串最小值作负对照，避免引入转换表达式。开关剪枝时定长
均选两层完美哈希，字符串在 5、6 MiB 走直接聚合，8 MiB 才选普通哈希合并。
dmstored9.fuPhi9 9 项通过，含 NULL 键、定长合并、变长拒绝与结果。dmfinal.f9Q54c
原星型及溢出 2 项、强制 CBO 合并 SQL 1 项通过。早期 dm9.fmsF82 的两项失败已由上述
批次复验，原外部 300MB、64MB 和默认部分聚合 SQL 通过。定向批次无跳过。

### #9 统计快照的序列化上下文试验范围（2026-12-23）

014461d13fd 独立增量树，prof9.3NfMzk 的 q03、q04、q11 各 48 次 EXPLAIN，
复用 1 ms 进程 CPU 采样。SerializationData 构造析构分别 128/2377、71/3194、101/2447，
300 次均在统计快照的 BinarySerializer::Serialize<BaseStatistics> 下。此次只试同一快照
同批列复用序列化器，保持字段顺序、完整字节、取消点与独立所有权。复用原生 Begin、End
和 MemoryStream::Rewind。无跨快照缓存，不重开复制、过滤或候选范围。按原三例 ABBA、
BAAB 比较改前改后，核对结果、峰值及采样。没有超噪声时间收益或引入回归时撤回。

### #9 统计快照写入器试验关闭（2026-12-23）

ser9.VA4a4W 的 73 项定向验证通过，零跳过，最高 79°C。嵌套、字符串、数值和缺失列
逐字节对照独立消息，保留原生统计隔离、布局、定价、剪枝与阶段验证。sercmp.4sZliG
前后 33692 文件及驱动、两份二进制指纹一致，最高 64°C。原 shell SHA256
f12da9448fc87e39101ac5489b692c9b691b278669e07823fcb5bcd8d0450078，
试验 shell 072d6ec2136c0df5c693465660e97d9997a9e5f28c5e2e06e519a3413417d6dd。
[168 条正式样本](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_snapshot_writer_trial.csv)，
含预热 192 组结果通过。噪声带沿用 A 两窗中位差及四窗各自 MAD 的最大值乘三，单位 ms。

| 查询 | 规划 A → B | 噪声带 | 查询 A → B | 噪声带 |
| --- | --- | --- | --- | --- |
| q03 | 46.145 → 44.559 | 2.222 | 47.890 → 46.359 | 2.178 |
| q04 | 62.254 → 62.487 | 5.366 | 63.884 → 64.076 | 5.307 |
| q11 | 47.402 → 45.978 | 2.642 | 49.268 → 47.751 | 2.851 |

缓冲池中位峰值和临时目录峰值均未变。时间变化均在噪声内，已撤出试验及专用测试。
停止追逐单个辅助函数。规划门仍阻断；后续只在有减少整体搜索重复工作的结构性证据时重开。

### #10 当前提交树集成范围（2026-12-23）

冻结远端一致的 f03e7c6b381，树 144ce248ae2a3c08788088b003c9137e82f54a44。
相对 f7b7b0f 有 50 份源码及测试变化，包含 CBO 计划、共享统计、聚合状态、连接重放及
并行存储提交。原专项增量验证未包含同期存储代码，原集成未覆盖上述修改与新用例。
#8 受控门和统计、聚合、连接定向已完成，写入器试验已撤出。按 Git 树重新导出全部输入，
逐项核对摘要和模式，仅对字节及模式相同的文件保留时间戳，更新版本及提交号后由 Ninja
按命令与依赖串行增量构建。以本版 [cbo] 实际选集去重执行一次，另复核两份配置的提交版
CBO SQL 和先前涉及的默认路径失败项。独立临时目录、单 worker、两核亲和、温控。
不重跑全库、不引入工作区未提交文件，性能门及非 Linux 平台另列。

### #10 冻结版集成结果（2026-12-23）

[独立 Linux 记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_clean_f03e7c6.json)保留原失败及选集摘要。
构建前后 33696 项输入核对一致，六个运行文件摘要未变。CBO 对象的 1081 项依赖有效，
含 23 个专项头，无外部 GPORCA 依赖。编译命令未引用工作区，动态依赖仅系统库。
构建 10 条警告中九条来自 RocksDB，另一条为 C 编译参数。构建和测试峰值分别为 81°C、76°C。

- 专项 1347/1352。两项宽聚合共享选胜、一项重复需求域选胜、一项哈希初始化计价和一项物化聚合复用失败。
- 告警转错误 42/43，复现物化聚合复用。关闭优化器 41/43，未用聚合和 UNNEST 输入的转换报错。
- 旧全库非 RocksDB 失败项 10/10，另在保留两核亲和且不覆盖线程设置时 reset_threads 通过。
  后者定位配置差异，未证明原覆盖参数下通过。未纳入工作区修改及后续存储提交。
- 各选集零跳过。按原例及受影响相邻项验证修复，保留本次失败记录，不据此关闭产品门或跨平台验收。

### #10 精确工作量与未用列配置复验

受限去重原例的普通哈希候选比旧断言多出 262144。按执行器配置另计一次初始槽位，
保留逐行哈希、偏移批次和受限候选原式。76f4eefa116 的 cbo_limited_key_work 通过。
关闭优化器时未裁列，未使用的无效转换仍会执行。native_unused_aggregate 与 unnest
显式检查关闭时的转换错误，开启后检查两档预算的原结果、序列及异常，最后恢复设置。
两个文件在默认、disable_optimizer 和 warnings_as_errors 下各 2/2，零跳过。
保留宽聚合两项、重复需求域及物化聚合四项选胜差异，未改产品实现或扩大重跑。

### #4、#10 宽聚合共享选胜

冻结版 1024 组、640 个键输出位置且含常量的两条原例均误选宽物化。
同宽固定图已有[执行对照](gporca_alignment_a5_6_expression_sharing.md)，高基数下宽物化慢于独立执行。
ColumnDataCollection 的 TemplatedColumnDataCopy 对每列按行读取选区并赋值或写无效位。
原模型按向量数计初始化，却对整行只计一次复制。现从生产者输出类型取顶层列数，
表和溢出缓冲的列集合各按实际值数计复制，字符串堆分配不增加列数。保留向量初始化、
字节、内存、直接交付及剪枝下界。未改系数和搜索预算。

独立增量单任务 29 步，成本头的 20 个依赖对象均已更新。单列与双列等宽对照覆盖空、
单行、整批和跨批。固定与自适应计划、剪枝与不剪枝两个原例均通过，低基数仍共享。
首批 14/15，相邻去重后 25/26，零跳过。失败仍为物化聚合复用和重复需求域两条原例。
本项未解决 #4 的留出资源准入及执行器回退问题。

### #6、#10 固定需求键与 SEMI 存在性

原预算下通过 SearchInspection 检查重复需求域。固定 5 行的键集合先分组再做 SEMI，
单次初始化 262144 个哈希槽，限制图成本 315629，高于直接图 105128。
沿用域优化器的准入、键提取和比较类型，仅在新生成的固定键 SEMI 上直接使用分组输入键。
重复键不增加探测侧输出，外层需求保留重复及 NULL，运行时 CTE 域不变。
原断言及相邻覆盖限制、运行时域共 3/3 通过。剪枝开关下均选限制图，模型成本 53469，
可选工作量分别从 15374、15348 降至 14367、14341。未测墙钟收益。

### #6、#10 物化聚合来源和失败集复验

裁列发生在逗号连接转比较连接之前。PreserveAggregateInputs 需要从 MARK 下的聚合参数和
物化生产者两端识别同一来源。允许过滤的列来源查找现在也按绑定穿过 CROSS_PRODUCT，
防止提前删除后续复用需要的 price。完整总体来源和聚合复用的内连接、谓词、扫描配对证明不变。
物化复用同过滤、异过滤、原生聚合复用及未用列等 6 项通过。

[同版复验](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_recheck_f03e7c6.json)以原 33696 项输入及九个变更文件构建，
逐文件核对摘要。按冻结版失败清单恢复原选择和配置，专项 5/5、告警转错误 1/1、禁用优化器 2/2，
无跳过。关闭这批已知回归。原始整组选集结果保留，不将失败集复验当作新版本全量通过。
后续按 #4 交付保证、#6 矩阵、#9 产品门和 #11 平台范围继续。

### #4 恢复条件与 #6 表达式规则覆盖

[运行时判环结果](gporca_alignment_a6_cte_admission.md#复用运行时判环结果的边界2026-12-23)
不能跨重放复用，留出准入仍开放。继续 #6 第 1 项的实际改写证明。
原目录测试无法区分规则匹配、改变表达式和原生回退。40 条注册共用 ApplyRule，按规则名和已有
SQL 内容选取 42 份文件，每份一次，单 worker、两核、预算 300000。仅独立临时树在
NormalizeInput 的 VisitOperator 作用域内记录实际替换或就地改写的规则序号。按文件核对
测试结果，失败和未命中单列。排除全库、全 CBO、重跑整个表达式目录和新增组合枚举。
探针不进入产品，不将诊断构建当作交付验收。

### #6 第 1 项实际改写和动态日期分量

[逐文件命中记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_expression_rule_hits.json)按 CreateDefaultRules
的注册位置从 1 编号。仅在 NativeRuleAdapter::NormalizeInput 调用 VisitOperator 的线程作用域内，
ApplyRule 返回替换或报告 rule_made_change 时记录。42 份中 35 份完整通过，覆盖 28 条。
另 7 份在 EXPLAIN 或 EXPLAIN ANALYZE 失败，计入失败前的命中可观察到 34 条。失败行保留，
后续语句不计通过。join_dependent_filter 第 27 行是易变谓词的计划断言，仍须核对实际求值。

针对未在通过文件中观察到的 12 条规则，补充 expression_rewrite_boundaries.test。
直接传常量日期分量由绑定器改写，改用 CASE 在重写阶段暴露常量后发现闰日返回 1.43e-322，
预期 29。动态 date_part 绑定为 DOUBLE，替换后的 day 返回 BIGINT。原先直接交出替换表达式，
现在用 BoundCastExpression::AddCastToType 转回原类型。新增原生回归检查类型、投影、加法、
过滤及 NULL。新 CBO 文件通过并命中剩余 12 条。两批合计覆盖 40 个实际改写入口，
不推断每条规则的所有条件或失败文件已验收。

临时探针已撤，重新核对 33698 个输入，单任务恢复构建最高 79°C。无探针版本默认 6/6、
开发 CBO 4/4，warnings_as_errors、disable_optimizer 分别 2/2，零跳过。包含两个新文件、
日期、时间戳、间隔和日期截断相邻检查。未将诊断版计时用于产品评价。

### #6 表达式重写后的可选行组过滤（2026-12-23）

对照第 33 条规则的易变分支。10×10 自连接用两条从 100 起的序列代替 random，
条件为 (a.i < nextval('l') AND b.i > nextval('r')) OR (a.i=0 AND b.i=2)。
原生 Blockwise NL Join、开发 CBO 预算 0 和 300000 的 Filter 上置计划都返回 1，
两条序列终值均为 199。该例未观察到下推或重复求值，原计划断言仍保留。

not_conjunction_simplification.test 第 20 行原来读 9/9 组。SearchInspection 显示有无
可选过滤的扫描均按百万行、8000000 B 计价。复用分组聚合定价的有界分区快照和
ExpressionFilter 统计判定，单机普通表扫描、单列可选 OR、至多 16 个直接列与常量比较、
2–64 组，逐组计统计访问。在精确行数、列范围和总行数一致时仅扣可排除组的读取字节，
保留扫描输出、残余表达式、执行期判断和扩展原有计价。无持久化不代表统计不精确。
先按写入状态限制时测试器仍读 9/9，改用列范围精度后原开发配置整份通过，零跳过。
同分布 shell 读取 2/9，估计读取 1118720 B。只证明扫描范围改善。

新增三组有序、重叠及更新列对照，开关剪枝核实读取估计和输出基数。含扫描恢复、分区扫描、
默认 NOT、zonemaps 共 9/9。原 7 份计划失败中此项关闭，另外 6 份保留原断言。
string_prefix 已读取 1/82，predicate_factoring 提取的 OR 两项换序，date_trunc 的
IS DISTINCT FROM 还含 NULL 分支。move_constants 浮点负号和 contains_to_in_clause
稀疏列表的计划仍需区分求值或读取损失，禁止只为文本匹配改选计划。

### #6 稀疏 IN 与零列过滤（2026-12-23）

在 250 万随机排序整数上对照 count(*)，开发 CBO 预算 300000、两线程，
the_id IN [1,42,999,12345,99999,100001] 触发 Zero-output Filter has a nonempty projection map。
IN 改写生成 MARK 时以空映射推断全列输出，覆盖了只传递行数的合同。改用
LogicalFilter::HasProjectionMap()，已有限列及零列都保持原样。filter_region 新增 IN
及 NOT IN，连同原生 contains_to_in_clause、expression_rewrite_boundaries 共 3/3，零跳过。

同表原生和 CBO 各三次均返回 6，墙钟分别 4–6 和 13–15 ms。另对 250 万个非空
DOUBLE 求和统计 -x < -2.5，均返回 2499997，分别 3–4 和 5–6 ms。CBO 保留 isnan
保护，稀疏列表原 EXPLAIN 使用过滤。计时含规划，不能据此归因于执行或证明增加读取。
保留稀疏列表差距供 #9 同版评估，本轮不增加选胜特例。

其余六份差异的临时副本只将 108 个 EXPLAIN 查询改作 statement ok，保留结果断言。
五份通过，join_dependent_filter 在 require tpch 处跳过，未验后段 Q7、Q19。
沿用此前 volatile 序列对照。原六份计划断言未改，诊断不计作原文件通过。
结束本轮表达式差异分类，转回 #6 物理入口和剩余矩阵。

### #5 聚合选胜与 #6 写入入口复核（2026-12-23）

3478bf18106 独立增量树的 Linux shell SHA256 为
9c6a6026aa05a446db1bddf814c6eea0a596922e80c7a86f22147ac85469d757。
[八组逐例结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_avg_selection_3478bf1.csv)沿用
[原分布](gporca_alignment_a5_avg_sum_cost_audit.md#两组与密集样本同版对照680b4a96942)及行数。
单线程、256 MB、预算 300000，INTEGER 键和值，查询 SELECT g, avg(x) AS a0, sum(x) FROM t GROUP BY g。
按原生与开发 CBO 分别执行，比对去表头、按行字典序排列、每行 LF 结尾的 CSV，另核对完整键集合。
EXPLAIN JSON 中每例只有一个聚合节点，均为完美哈希。五个双组样本保留 AVG，
其余三例用 SUM 和 COUNT，与 a6_avg_clustered.csv 两轮选择一致。未重测计时或剪枝。
小样本原计划失败保留，停止重复归因。后续按 #9 处理规划性能和未完成的资源验收。

[有序导出、分区路径及写入统计](gporca_alignment_a5_family_audit.md#6-有序导出2026-12-23)
三处准入缺口已关闭。其余 #6 矩阵项仍按各自证据核对。

### #9 归并后新组的布局（2026-12-23）

prof9.3NfMzk 的 q03 在 2377 次采样中有 200 次进入 ExtractGroupPlan。
首次归并后新组即使与归并无关，首次读取布局也会提取代表树。沿用捕获边界核对，
仅当每个直接输入仍为代表、缓存版本有效、槽位恒等、绑定和类型含排序规则均未变时，
用新组声明初始化已有布局缓存。别名、过期或换序仍完整提取。无新缓存字段、规则或依赖。
新回归要求独立过滤首次读取没有 REMAP，已归并输入的过滤输出与代表树一致。
laynew.Vxo0h7 的布局、历史归并、Memo、导出、Q16 等 34 项通过，无跳过。

05a20e8d488 对本批独立增量树，沿用 S0 两线程 1 GB 配置，开发 CBO。
[168 次计时](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_new_group_layout.csv)按 ABBA、BAAB，
每进程预热一次测七次，校验全部结果及类型。另比对 EXPLAIN JSON 逐字节一致。
单独启用内存 DEBUG 日志读取 MemoProfileKind::REMAP，计数含算子复制和输入重映射，
不使用调试时间。各例前后可选工作、组、表达式和上下文数相同。

| 查询 | REMAP 次数 | 规划 ms | 规划噪声带 ms | 总时间 ms | 总时间噪声带 ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| q03 | 5173 → 4776 | 47.497 → 46.128 | 3.913 | 49.232 → 47.911 | 3.832 |
| q04 | 1854 → 1157 | 62.805 → 60.949 | 2.281 | 64.430 → 62.563 | 2.469 |
| q11 | 1639 → 1057 | 47.184 → 45.971 | 2.243 | 48.902 → 47.774 | 2.413 |

噪声带取改前两窗中位差与各窗 MAD 最大值的三倍。峰值缓冲中位数分别维持
9532296、5305416、9492408 B，临时目录峰值为零。保留已证明的重复工作削减，
未证明墙钟提速，原规划预警仍开放。到此停止该布局试验。两份 shell 前后 SHA256 校验一致，
依次为 9c6a6026aa05a446db1bddf814c6eea0a596922e80c7a86f22147ac85469d757、
114242ce1b4f95750248cc4e14f3fb88094e56c80e53d536cc1899ee826f8876。

### #10 f44d384 冻结版集成

远端 f44d384fc86，树 55888c49de0877d822a0715286288e9f1ad460c2。相对 f03e7c6b381，
源码与测试共 27 份变化，含前次失败修复、表达式、Memo、COPY 和并行存储提交。
[本轮记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_clean_f44d384.json)保留选集、日志和六份运行文件摘要。
独立临时索引核对 33703 份输入的文件内容、模式和链接，前后均一致。目录额外三份 Python
字节码位于 scripts 缓存，编译命令无原工作区路径。CBO 对象 Ninja 依赖 1087 项有效，
含 23 个专项头，未引用 GPORCA 或 GPOS。shell 动态依赖为系统库。Linux 串行增量 102 步，
构建最高 81°C，七条 RocksDB 警告和一条 C 编译参数警告。测试最高 79°C，未触发热保护。

- [cbo] 实选 1358 项无重名，384 秒全部通过。含 TopKey 取消恢复、Q16 两例、写入统计及布局。
- 提交树 44 份专项 SQL 与选集一致，warnings_as_errors 和 disable_optimizer 分别 44/44。
- 既有默认路径 10/10。reset_threads 单独移除线程数覆盖、保留两核亲和后通过。
  未声称带线程覆盖也通过。全部批次零跳过、无重试。
- e7c6acc5699 相对此冻结版只增加存储文档。结束本版集成复核，保留原失败历史。
  此结果不覆盖全库、强制开发配置的原 AVG 计划门、性能预警、非 Linux 平台或后续源码变动。

### #9 双连接资源复核

[共享缓冲池小额预留修复](gporca_alignment_a6_cte_admission.md#双连接溢写与小额预留)通过定向验证。
最终提交树需覆盖此变更和窗口回放测试。#4 执行器回退保证仍待解决。

### #10 6da107a 冻结版集成

[选集与运行摘要](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_clean_6da107a.json)对应 6da107ac151。相对 f44d384fc86，
生产代码仅改变缓冲池驱逐准入，另有窗口回放及缓冲池测试。独立索引核对 33705 份文件，
构建前和回归后均一致，六份运行文件摘要一致。Linux 串行增量 84 步，构建与测试最高均为
76°C。构建保留六条 RocksDB 警告和一条 C 编译参数警告。

- CBO 1359/1359，选集仅增加分区窗口单个分组生产者回放。缓冲池另跑 18/18，含末尾小额预留。
- warnings_as_errors 和 disable_optimizer 各 44/44。默认路径原选集 10/10。
  reset_threads 单独去除线程覆盖，保留两核亲和，1/1。各批零跳过、零重试。
- 结束本版 Linux 集成复核。未跑全库。本门不覆盖开发配置的 AVG 原计划断言、规划开销、
  CTE 留出损失或其他平台。未发生相关变更时复用本记录。

### #6 递归键与裁列复核

[输出映射](gporca_alignment_a5_family_audit.md#递归键探测的输出映射)已覆盖完整键和部分键。
[双递归输入裁列](gporca_alignment_a5_family_audit.md#裁列后的-union-all-输入类型)已修复
第 186 行的准入错误。[部分键成本](gporca_alignment_a5_family_audit.md#递归探测的键提取与命中后过滤)
已恢复第 66 行原计划，key_union_plan 整份通过。key_probe 第 775 行仍为通用连接计划差异。
未将回退结果通过计作原计划验收。

### #6 MARK 结果与原计划分开核对

1dffc0ed739 对应增量树，开发 CBO 预算 300000。recsql.1NYc1h 的两个原文件均失败。
`mark_join_binding_locality.test:46` 要求双 SEMI。mark1.lF8D3e 在开关剪枝时均生成该候选，
外层 MARK 和 SEMI 使用相同的孩子记录 66、29，成本同为 35.0813。SEMI 恢复标记列多一次投影，
整根 54.0876，高于选中根 49.0876。`mark_join_simplifier.test:24` 保留了 IS NOT DISTINCT FROM，
原断言要求普通等号。保留两项原门，不调价，不放宽非空证明。

recsql.zr2Zyh 仅把临时副本中 EXPLAIN 改为检查执行成功，保留全部结果断言，
追加 0 至 99 的探测列对单键 1 的 NOT IN 预编译查询，向构建表插入 NULL 前后计数为 99 和 0。
两份诊断副本通过，未覆盖所有后续计划形状。停止本轮计划差异探索。
下一步回到 #4，核查新固定直接交付模式的取消、释放及重用是否有对应证据。

### #4 双分组直接交付中断恢复

原 CTELifecycleQuery 的流式分支只有一个无分组读者。复用 CTELifecycleSource 和 PrepareFixedCTEPlan，
新增 `[cbo_cte_grouped_interrupt]`。单、双线程分别固定两个直接分组读者，生产者输出三批后注入中断，
确认活动源归零。再次执行同一预编译语句得到 257 和 509 个组，交换层两个直接读者，工作表为空，
销毁语句后缓冲池用量回到基线。覆盖生产端中断与重用，未测中断瞬间峰值、跨节点或外部取消。
groupcancel.7eyD6l 增量树 33705 项核对通过，串行构建及分组读者、生命周期两组共 7/7，
零跳过、零重试，最高 69°C。未改生产路径。

**#4 外部取消及旧组残留复核**　原恢复输入包含故障前所有键，残留组可能不改变计数。
提取已有等待生产者的外部取消逻辑，单、双线程分别覆盖源内中断和另一线程调用 Connection::Interrupt。
三批后取消，再把同一源缩为 17 行。两路均只有 17 组，直接交付、空工作表和释放后基线检查通过。
groupreset.P3gw7X 增量树 33705 项核对通过，串行构建和分组读者、外部取消 6/6，零跳过、零重试，最高 69°C。

源码核对显示 EstimateCTEDelivery 仅在全部读者紧接独立分组输入且无缓冲、物化读者时固定该数量。
CostModel 仅为该模式免除工作表回退预留。固定构造检查扫描数，PhysicalColumnDataScan 检查独立分组
sink 和直接注册资格，PhysicalCTE 复核实际直接读者数。合同失配触发内部错误，不会悄然物化。
本项关闭固定双分组的中断恢复核查。其余交付模式和实际峰值仍按 #4 验收。

**#4 [固定分组输入的峰值复验](gporca_alignment_a6_cte_admission.md#固定分组输入的峰值复验)**
两份原样本 12 次固定执行均通过，产品均选共享，未观察到回退或全池超限。
关闭这两份 H=1 样本的峰值复验，保留混合交付和分布式资源门。

**#4 [固定分组与混合自连接并发](gporca_alignment_a6_cte_admission.md#固定分组与混合自连接并发)**
同实例双连接四轮均保持各自交付模式，结果与资源释放通过。关闭该组合核查，未证明严格并发峰值。

### #4 递归步骤内重扫

`[cbo_recursive_delivery]` 新增单、双线程固定计划。复用 CTELifecycleSource 与 InstallFixedQuery，
在生产端投影前驱键，关闭 join_order、build_side_probe_side，确认两个工作表读者且没有交换。
连接左侧为工作表扫描，右侧为递归增量，避免不变构建缓存掩盖重扫。四个整批加一行只生产一次，
种子及各递归步骤按向量大小依次取出五个不同键。检查工作表总行数、初始化次数和活动源归零。
rescanprod.lOO5AK 串行增量树核对 33705 项，递归交付、递归成本和连接输入 10/10，零跳过，最高 71°C。

RequiresCTEMaterialization 对含递归查询要求物化，NativeCostModel 对递归步骤按估计次数累计 CPU、
读写及溢写。该验证不赋予普通消费者通用 rewindability，也不证明估计次数和真实轮数相同。
诊断中直接用 i=x+2048 做连接键未通过准入。rescanprobe.JGHnz6 对测试源改写为 CROSS JOIN
后接 WHERE i=x+2048 时通过准入但直接优化报告无可行计划。8193 行表和 range 对照可选计划。
测试源声明 200000 行，实际 8193 行。保留基数及资源条件差异，未将该形态计为通过。

### #4 递归工作表准入的整数序列统计

crossgate.fricd3 在普通 range(8193) 上复现 256 MB、2 GB 无可行计划，24 GB 可规划。
crosscost.5YfNO4 单独检查成本树，i=0 缺少可用域，种子 1638.6 行，步骤约 268.5 万行，
递归结果 26.85 亿行，外层工作表使峰值估计达 229.6 亿字节。复用 TableFunction::statistics、
RangeFunctionBindData 和 EstimateEqualityRows，限定整数序列已绑定输入的不同值数。
不调整资源上限、递归轮数或未知来源默认选择率。定向统计、递归与正反步长 69 项通过。

按 TEST_CASE 分割 test/optimizer/cbo*.cpp，1319 项中 290 项直接使用 range 或 generate_series。
旧验收没有该统计，局部测试无法覆盖跨族排名、固定计划和预算变化。安排一次 [cbo] 与三份
table_function 整数序列测试，单 worker 两核，包含同版定向项以检查整组选集一致性。
复用原两个驱动核对规划和估价，排除全库及计时。若出现明显回归，先核对统计来源和原假设。

rangendv.jp5L9l 增量树 33705 项核对通过。rangegate.IsPUhB 共 1367/1367，零跳过和重试，
最高 73°C。复验客户端 EXPLAIN，8193 行在 256 MB 可规划。正向 range 和反向 generate_series
在此上限下执行分别得到 20480、40960。crossselected.PrLxHG 以 2 GB 读取完整优化流程胜者，
8193 行种子估计 1 行，步骤 1638.6 行，根峰值估计约 15.2 MB。绕过准备的原始 Memo 驱动
仍给出旧估计，不能将其作为产品胜者。测试后快进 58f9f971372 的存储文档和 RocksDB 测试。

关闭整数序列等值种子缺失不同值统计。步骤内表达式等值过滤仍走默认选择率，
20 万行无附加条件时估计 40000 行每步，根约 344.7 MB，2 GB 可规划，256 MB 仍拒绝。
无列统计的自定义源仍拒绝。保留两项差异，不为该查询降低资源门或更改未知列的统一选择率。

#### 跨输入等值过滤的收尾

67d117e91eb 后仍被 256 MB 拒绝的 20 万行样本，递归步骤的 i=x+2048 原按默认选择率估为
40000 行。复用 Memo 槽位映射、BindingPrefixIndex 与 ApplyCardinality。仅对直接位于笛卡尔积
上方的单个普通等值条件，在直接列有观测或精确域、非易变函数的列引用全部来自另一输入时，
用输入行数除以直接列当前不同值数收紧点估计。保留原结构上界，不把跨行变化的值当作全局常量。
同侧、混合引用和 NULL 安全比较保持原估计，外部参数与分区估计仍走各自路径。

crossdomain.IqOdn1 独立增量树 33705 项核对通过，统计、递归交付及 SQL 69/69。原样本在
256 MB 下执行得到 9734144。crossclose.qZPnb9 原客户端预检通过，2 GB 下读取选中树，
每步估为 1 行，根峰值估计约 2.88 MB，属于模型值。交叉连接、递归键及连接输入相邻回归
17/17。两批零跳过、零重试，最高 78°C。本次未重跑上一批完整 CBO 选集。
关闭有域证据的原例。无列统计的自定义源仍无可行计划，保留该限制，未降低内存准入门槛。
