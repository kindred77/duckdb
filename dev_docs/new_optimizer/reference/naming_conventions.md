# CBO 函数命名约定与改名表

本轮只调整函数命名及对应调用、文档，不推进已暂停的 S2–S4 实现。

## 命名约定

- 遵循 DuckDB 的 PascalCase。读取使用 `Get...`，判断使用 `Is...` / `Can...` / `Requires...`，操作写明动词和对象；可能因预算不足失败的消费操作用 `TryConsumeWork`。
- 对齐 GPORCA 的 Group、GroupExpression、Binding、Insert、Merge、ExtractPlan、Schedule 等概念，避免 GPOS 的 C/P/F/Ul 类型前缀。不要求本地适配接口与 ORCA 在参数、所有权或算法上相同。
- `ResolveGroup` 沿合并关系取得当前代表组；`GetExpressionGroup` 保留表达式最初所属组。`ExtractLogicalPlan` 提取代表表达式，不代表已实现成本最优选取。
- 保留清晰且已有规范约束的名字：构造/析构、运算符、`GetTask`、`CheckInterrupt`，以及原生虚函数 `Copy` / `Equals`。测试辅助函数不视作对外 CBO 接口。

## GPORCA 对照

参考目录：`/home/kindred/mywork/projects/cpp/yihudb/optimizer/libgpopt/include/gpopt/search/`，只读。

| 本地命名 | GPORCA 语义参考 |
| --- | --- |
| `InsertLogicalPlan` / `InsertGroupExpression` | `CMemo::PgroupInsert` 的表达式插入职责 |
| `MergeGroups` | `CMemo::GroupMerge`；本地显式接收输出映射 |
| `ResolveGroup` | `CGroup::ResolveDuplicateMaster` / `PgroupDuplicate` 的代表组关系；本地为只读解析 |
| `GetExpressionGroup` | `CGroupExpression::Pgroup` 的所属组访问 |
| `ExtractLogicalPlan` | `CMemo::PexprExtractPlan` 的计划提取术语；本地目前不选成本最优解 |
| `EnumerateBindings` | `CBinding::PexprExtract` 的模式绑定枚举职责；本地用回调输出 MemoBinding |
| `ScheduleTask` / `ExecuteTasks` | `CScheduler::Schedule` / `ExecuteJobs` 的任务调度及执行职责 |

## 已实现函数改名表

表中未带类名的条目限定于 CBO 新模块，不代表修改 DuckDB 原生同名接口。

| 原名 | 新名 |
| --- | --- |
| `Canonical` | `ResolveGroup` |
| `Import` | `InsertLogicalPlan` |
| `ImportInternal` | `InsertLogicalPlanInternal` |
| `Insert` | `InsertGroupExpression` |
| `InsertInternal` | `InsertGroupExpressionInternal` |
| `InsertEquivalent` | `InsertEquivalentExpression` |
| `Merge` | `MergeGroups` |
| `OutputSlots` | `GetOutputSlotMapping` |
| `OutputBindings` | `GetOutputBindings` |
| `Materialize` | `ExtractLogicalPlan` |
| `Expressions` | `GetGroupExpressions` |
| `Snapshot` | `GetOperatorSnapshot` |
| `Children` | `GetChildGroups` |
| `ExpressionGroup` | `GetExpressionGroup` |
| `GroupCount` | `GetGroupCount` |
| `ExpressionCount` | `GetExpressionCount` |
| `Version` | `GetVersion` |
| `Representative` | `GetRepresentativeExpression` |
| `Normalize` | `CopyOperatorWithRemappedInputs` |
| `Build` | `ExtractGroupPlan` |
| `BuildExpression` | `ExtractExpressionPlan` |
| `RemapInputs` | `RemapInputBindings` |
| `ValidateTree` | `ValidateLogicalPlan` |
| `Reaches` | `CanReachGroup` |
| `Union` | `MergeGroupRepresentatives` |
| `UnionMapped` | `MergeGroupsWithOutputMapping` |
| `RebuildIndex` | `RebuildExpressionIndex` |
| `Occurrences` | `CollectEvaluationOccurrences` |
| `Correlations` | `CollectCorrelatedReferences` |
| `Capture` | `CaptureOperator` |
| `Validate` | `ValidateSupportedOperator` |
| `CloneForMaterialization` | `CopyOperatorWithoutChildren` |
| `Operator` | `GetOperator` |
| `Bindings` | `GetOutputBindings` |
| `ChildBindings` | `GetChildOutputBindings` |
| `ChildTypes` | `GetChildOutputTypes` |
| `RequiresOccurrence` | `RequiresSeparateEvaluation` |
| `Consume` | `TryConsumeWork` |
| `RecordMandatory` | `RecordMandatoryWork` |
| `Used` | `GetConsumedWork` |
| `MandatoryUsed` | `GetMandatoryWorkCount` |
| `Exhausted` | `IsExhausted` |
| `AddTask` | `ScheduleTask` |
| `DependsOn` | `AddDependency` |
| `Run` | `ExecuteTasks` |
| `Enqueue` | `EnqueueReadyTask` |
| `CheckDependency` | `CheckDependencyCycle` |
| `Submit` | `InsertCandidate` |
| `Records` | `GetCandidateRecords` |
| `MemoExpressions` | `CollectOperatorExpressions` |
| `MemoLocalEquals` | `OperatorParametersEqual` |
| `CopyMemoExpressions` | `CopyExpressions` |
| `CheckDepth` | `CheckDepthLimit` |
| `Hash` | `HashGroupExpression` |
| `Equals` | `GroupExpressionsEqual` |
| `MemoPattern::Group` | `MemoPattern::CreateGroupPattern` |
| `MemoPattern::Node` | `MemoPattern::CreateOperatorPattern` |
| `NativeRuleAdapter::Match` | `NativeRuleAdapter::EnumerateBindings` |
| `NativeMemoMatcher::Visit` | `NativeMemoMatcher::EnumerateGroupBindings` |
| `NativeMemoMatcher::Children` | `NativeMemoMatcher::EnumerateChildBindings` |
| `NativeMemoMatcher::Emit` | `NativeMemoMatcher::EmitBinding` |
| `NativeMemoMatcher::CheckVersion` | `NativeMemoMatcher::CheckMemoUnchanged` |

未实现 registry 的待办测试也统一使用 `RegisterRule`、`EmitCandidate`、`GetCandidateRecords`、`GetRuleTriggers`。
原始验收日志、源码指纹、历史草稿和评审保留当时的名称；当前接口以代码和本表为准。

## 验证边界

- 已构建：`duckdb`（含静态库）、`src/libduckdb.so`、`test_cbo_memo`、`test_cbo_scheduler`，退出码均为 0。
- 已实现 CBO 专项：48 个用例、599 个断言通过，覆盖 Memo、调度器、matcher 和候选提交。
- registry 头文件尚未实现，是暂停前已存在的编译阻塞。原测试文件包含 7 个 registry RED 用例，本轮完整保留；完整 unittest 目标仍有该阻塞。
- 专项验证从临时副本提取已实现的 13 个 matcher/候选用例，使用当前 CMake 编译参数编译，并与改名后的共享库及 Memo/调度器测试重新链接。过程不改源文件，不添加跳过宏，不覆盖标准 unittest 二进制。
- 执行了定向格式化、`git diff --check` 及旧函数调用扫描；未重跑全库默认测试集。

[构建日志](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/naming_linux/build.log)、[共享库日志](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/naming_linux/shared_build.log)、[专项测试日志](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/naming_linux/cbo_tests.log)、[专项验证脚本](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/naming_linux/verify_implemented.py)。
从仓库根目录重新构建上述目标后，可运行该脚本；临时对象和测试程序位于 `/tmp/cbo-naming`。
