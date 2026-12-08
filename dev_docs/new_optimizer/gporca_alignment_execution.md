# GPORCA 框架对齐实施记录

- 总清单：[A0–A7](gporca_alignment.md)；目标合同：[A0 对应表](gporca_alignment_a0.md)。
- 当前目标：推进 A0–A4；每个独立切片验证后提交并 push，保持旧产品门与未提交工作边界。

## A0：参考和框架合同

2026-12-08 已提交 `5c8981e7f60` 并 push。固定 73 个参考文件的原始字节指纹、状态/方法索引及 41 个已有未提交文件的处置记录；完成类/方法/状态、所有权、适配例外、目标接口和测试位置对应。检查参考指纹、JSON、文档链接和空白；既有产品源码未改。本地参考可更新，后续按实际文件差异登记，不改写 v1。

## A1.1：Job 所有权与规则执行接入（切片已验证）

此切片替换 scheduler 对通用回调的直接拥有方式，建立后续 typed Job 的执行/等待/完成生命周期；不是完整 A1 或 A4 验收。

合同与文件：

- `src/include/duckdb/optimizer/cbo/search_scheduler.hpp`：`SearchJob` 为不可复制、不可移动的多态执行对象；`Execute() -> SearchJobResult` 区分 YIELD 与 COMPLETED。`ScheduleJob(SearchTaskKey, unique_ptr<SearchJob>) -> SearchTaskId` 将所有权交给 scheduler，去重后的新对象立即销毁。
- `src/optimizer/cbo/search_scheduler.cpp`：task 拥有 job。YIELD 时保留同一对象和状态，等待已有依赖完成后继续；完成后释放 action，保留完成记录供后续去重和依赖查询。执行异常时清理全部未完成 action，原异常继续抛出，失败 scheduler 不可恢复。可选预算耗尽不伪造完成。
- `rule_registry.*`：`NativeRuleSearch::TransformationJob` 接入已有原生规则匹配、生成和原子提交；对应原框架 transformation 职责，不冒充 Group/Expression exploration job 的完整实现。
- `test/optimizer/cbo_scheduler.cpp`：已完成 child 的 action 先释放，再运行等待它的 parent；执行失败后其他待执行 action 也释放；typed job 的状态在等待/恢复中保留，重复 key 不重新执行或重复释放。

验证记录位于 [本切片证据](acceptance/artifacts/alignment/a1_job_lifecycle_v1/result.json)。原 scheduler 上两项资源释放测试实际失败，0 通过/2 失败，见 `red/tests.log`；RED 的测试编译和链接通过。新增 typed job 测试另验证直接对象入口及晚到依赖。随后 24 步 C++17 无 sanitizer 构建通过，生命周期/调度 13 项通过，完整 `[cbo]` 433 项通过、0 失败、0 跳过，59 秒。构建至回归结束的 56 个 CBO 源码/测试文件和 7 个明确引擎/运行输入身份相同；原先未提交的非接口文档路径内容未变，接口文档仅保留 A0 已提交的说明增量。文档/JSON/格式检查通过，未启动完整默认或所有产品门。

迁移边界：`ScheduleTask` 暂作 callback 适配入口，SearchEngine 的 context/evaluation 仍使用旧结构。A2 的物理 Memo、A3 的 OptimizationContext/CostContext 及 A4 的 Engine/各类 Job 状态机均仍开放。新 Job 基础接口和资源释放测试不能作为这些工作包的完成证据。
