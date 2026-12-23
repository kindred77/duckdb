# Task 8 / A6：列生命周期的局部变换边界

状态：**列生命周期局部化已通过对应回归；Q16 完整搜索、原计划门和完整 A5/A6 仍未完成**。基线`102f3d92e8a`。见[结果与身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_column_locality_v1/result.json)、[原始证据说明](acceptance/artifacts/alignment/a6_column_locality_v1/README.md)。

## 框架与原生职责

原生 ColumnLifetimeAnalyzer 在 Projection、Aggregate 和 SetOp 处创建独立分析器，重置所需列集合；这些子树的内部变换不依赖父层已经收集的列引用。MemoPattern 现在明确保留这些子根的组引用与输出布局，父变换不展开它们的所有关系实现，子 Job 继续探索内部候选。一个匹配帧中的多个不透明头只产生一次相同的组引用，其他需要展开的头仍会枚举。

列生命周期规则使用 BINDING_LAYOUTS 依赖；入口 Promise 只接 Projection/Aggregate，原生分析器和 SQL 列语义不变。父层记录 Filter 的 project_none、投影映射，以及 Join 等算子的投影映射，避免旧整片段同时产生的父层改进在拆分后丢失。原列生命周期整区域入口已替换；FilterRegion 仍被过滤下推及分区规则使用，不是废弃接口。

不透明输入在该变换中仅提供布局，不按真实空表求值，也不在父规则中检查或改写其表达式。volatile 输入保留原组、发生身份和求值位置；匹配区域自身的参数、volatile、副作用、深度、节点和预算保护继续有效。该布局访问不能直接推广给 FilterPushdown：谓词改写仍须有显式的边界合同。

## RED 与语义证据

独立复现给同一个深层 Projection 登记八种真正等价的 INTEGER→BIGINT→INTEGER 往返变体，加原始方案共九种；包含 NULL 与整数边界。原父规则生成九次、发布九条候选、消耗1111工作；当前在相同夹具中生成一次、发布一条候选、消耗72工作。这里是抽象预算工作，不是性能校准。

三项 C++ 回归覆盖六个场景：普通输出、常量输出、COUNT、原始 volatile 输入、父 Join 映射与独立子裁剪，以及 volatile 输入下的逗号连接屏障。前五个场景合计执行十次导出逻辑图，关闭重优化核对完整结果和序列求值次数。volatile 场景保留原发生身份，没有伪造九种等价调用。

第三项从真实 CostContext 提取列裁剪候选并构造固定原生物理图；Memo、优化器和统计对象销毁后重放两次。实际仍有一个 Cross Product，没有 Hash/Nested Loop Join；精确 BIGINT/INTEGER 元组、重复行、规划期不求值、每次输入求值三次及固定根身份均通过。

首次独立夹具遗漏子布局，以及首次单测错误复制 volatile 发生身份，分别被原有保护拒绝；这些是夹具问题，不计生产行为 RED。修正后的独立 RED 与单测 RED 保留。

## 全量发现及处理

首次完整 CBO 为706通过/2失败：除 Q16 搜索完成门外，旧逗号过滤测试要求“volatile 子树存在时完全没有候选”。局部布局裁剪现可合法地产生父候选，因此先新增上述固定图/求值证明并实际通过，再将旧测试改为只允许列生命周期规则、原始目标组，以及一个 Filter、一个 Cross Product、两个源、一个原始 volatile 表达式；禁止转成比较 Join。原常量 false 拒绝、规划期序列不求值及任意谓词 fallback 检查保持。Q16 搜索完成断言逐字保持，原 DISTINCT/AVG 计划断言未改。

最终完整 CBO 为 **708通过/1失败、0跳过，177秒**，仍不是全绿；唯一失败为 Q16 在原300000预算内完成搜索的要求，其四次固定根执行及结果检查通过。23项定向/相邻控制通过；五份公共过滤、Join、聚合 SQL 在默认及 warnings、serializer、disabled、verification_projection、verify_column_bindings 五种配置下整份通过。

原 DISTINCT 为22通过/1失败，仍在`distinct_aggregate_rewrite.test:431`；AVG仍在`avg_rewrite_profitability.test:38`失败，失败断言之后的语句不宣称已验证。20529项源码、十个运行/runner输入及原有用户工作保持；最终两项布局配置也独立核对了相同源码与运行字节。构建与诊断在新 MemoPattern 布局下完成，旧二进制未重用。

## Q16 当前进展和剩余范围

当前诊断仍为56个逻辑表达式；列生命周期规则生成调用45次、发布10条候选，前一审计纪元为246次、110条。停止时有62组/200总表达式、48个定价上下文；搜索推进到更多物理候选，但仍耗尽300000预算，返回原始成本2029.3020140342601。各纪元的计数不能替代相同条件下的耗时或峰值测量。

下一步继续原生过滤下推的局部依赖和不透明边界，并核对候选准备/上下文的实际工作分布。完整候选闭包、全部边界与生命周期对照仍归Task8/9；原Q16/AVG计划门、成本/资源实测、其余全族/规则/入口及Task10最终审计均保持开放。

## 远程集成纪元

功能提交`304d66226e4`后正常合并远程`37dee5e58bf`，合并提交为`3450a473d73`，无冲突。远程除未配置的Rocks改动外，删除了活跃扫描比较服务中一个过时回调字段的比较；该字段不在远程提交树的表函数声明中。本切片五个源码哈希及原有用户工作保持。见[源码增量和结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_column_locality_v1/integration_result.json)。

针对活跃CBO变化重新构建九个目标，并验证23项扫描、布局、屏障、原子发布及相邻控制；全部通过。另单独核对Q16：仅两种剪枝模式的四个原完成/预算CHECK失败，四次固定根结果及身份检查通过。当前20529源码和十个运行输入的完整字节身份保持。合并后没有重跑完整CBO或原DISTINCT/AVG文件，上文708/1及公共SQL各配置结果继续绑定各自原纪元。最终A6仍须按届时完整提交树验证构建与产品门，不能把含已有未提交工作的工作区构建外推为干净提交构建。

后续[不透明输入语义边界](gporca_alignment_a6_opaque_input.md)已移除片段的假空表载体并通过对应回归；本页计数保留原纪元，原生过滤下推及全部剩余验收范围继续开放。

## 局部准备与全区域列生命周期对照

2026-12-20，P0 #2，基线 603c22367e7。复用 cbo_filter_locality 已有的完整区域绑定方式和原生
ColumnLifetimeAnalyzer。原过滤对照只提交扫描过滤变化或交叉连接数量变化，无法检出单独遗漏的列裁剪。

| 入口 | 可变范围及所有权 |
| --- | --- |
| 过滤 | NativeFilterProperties 按输入组派生安全性和谓词。RelationFilterGeneration 只在局部片段上执行原生上拉、下推和扫描重写，冻结表达式用于对照。 |
| 列生命周期 | ColumnLifetimeBindingAnalysis 在投影、聚合或集合子边读取布局，复用原生未引用列和映射算法。未变分支引用已有组，变化路径校验类型及排序规则后构造。验证投影设置仍由原生算法插入合成节点。 |
| 聚合、TopN、集合、压缩、TopKey、Join、扫描 | 对绑定中明确展开的可变节点使用 ResumeBindingCopy，变换后捕获候选。组叶只传布局。Join 的查询图借用片段，TopKey 只展开至聚合，聚合输入继续引用原组。 |
| 标量与成本 | CSE 使用 MemoExpressionHandle 读冻结表达式。原生绑定服务取自当前优化器。统计准备按作用域使用传播器，物理终结从选中孩子重新取输入及统计。 |

核对 src/optimizer/cbo 下的规则注册、CMakeLists 和调用点。未发现生产规则调用 CopyBinding 或 ExtractLogicalPlan
做整树往返。前者仍用于测试参照，后者由 Memo 导出入口使用。全区域模式仍用于过滤安全证明，不能随旧改写路径删除。

新增 cbo_lifetime_closure。先运行注册的过滤和列生命周期规则至完成，再用独立注册表遍历完整区域绑定，
逐一调用原生分析器并将结果交回同一 Memo。要求每例实际提交对照，搜索完成且表达式总数和版本均不变。
九例包括普通过滤、空输出计数、嵌套换序投影、左连接、半连接、内连接、连接上聚合、UNION ALL 和 NOCASE。
与原过滤七例分别核对。带副作用、易变求值、别名和中断使用独立保护测试，不开放给无条件的原生对照规则。

Linux reldebug 单任务构建。首次测试规则漏填合法性回调，注册失败，补齐后定向通过。
含该用例的 98 项相邻检查通过，零跳过，最高 76°C。未跑全量。此处只证明上述输入在该规则集内的闭包，
全算子候选域和后处理覆盖仍随 #6、#8 核对。没有新的复制热点证据，不增加复制优化分支。
