# A5.5：实际阶段策略逐项验收

更新：2026-12-10。结论：**Task 7 / A5.5 已验收**。A5.4、全族/规则/入口迁移和 A6 仍未完成。
审计基线为 `85d07a1c853`：时间限制实现 `e0ab98820ea` 已合并独立存储更新；本次仅补验收与状态文档。

## 要求与当前证据

本表逐条对应[主清单](../../../gporca_alignment.md)和[Task 7](../../../plans/a5_a6.md)，没有将未完成的阶段功能转交 A6。
实际测试名、历史 RED 记录及最终源码身份见[关闭结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_5_closure_v1/result.json)。

| 要求 | 实现与实际断言 | 结论 |
| --- | --- | --- |
| 冻结实际规则集合，探索/实现 Job 消费策略 | Engine 在回调前复制序列并冻结全部有效位图；MemoSearch 求查询启用集合的交集，探索 Job 按位图创建 Transform，预算约束所有实现 Job。真实 Join 四组合验证第一阶段有物理实现且无 Transform，第二阶段只在查询启用时产生真实候选；同身份改换语义拒绝。 | 通过 |
| 先廉价完整方案，再开放昂贵探索；产品实际接入 | CostBasedOptimizer 默认阶段 0 无探索、额度 min(总可选额度/8,4096)，阶段 1 开放查询启用规则。必需 incumbent 使用首配置阶段 ID。16 个策略/额度/剪枝组合验证 32 次固定根和四次正常客户端完整结果；不存在旁路第二次搜索。 | 通过 |
| 局部额度/总预算与有效进展 | 同一 SearchBudget，阶段 scope 不重置查询计数；20 个原生图验证不同额度、后续阶段继续、40 次固定执行和逐阶段增量。局部停止后同阶段恢复、无 seed 后续发现方案、嵌套规则 THROW 所有权及查询额度优先均有断言。 | 通过 |
| 成本目标与停止时机 | 有限非负目标全序列预检；仅当前有效完整 winner 达标时结束后续阶段，返回独立 COST_THRESHOLD 状态。四个原生图八次固定执行；目标恰等成本、无方案不达标、回调修改输入及查询预算优先有独立断言。 | 通过 |
| 时间限制、正常超时及恢复 | 复用 TimePoint 与同一 scope；八个原生图 16 次固定执行。真实 100 ms 限制/110 ms 回调等待触发无方案超时，冻结的后续阶段找到完整方案；零时间同身份恢复、最大整数上限、查询/中断优先和 scope 释放均验证。 | 通过 |
| 阶段上下文隔离及旧 winner 失效 | 根与子请求都带阶段身份。原生 root task identity 回归的 late 分支明确断言第一阶段统计版本已旧、最终选择为第二阶段，遍历全部固定孩子核对阶段、版本和所属 key；环境/provider 版本及 Memo 合并另有失效回归。Engine 在合并阶段 winner 与判断成本目标前检查可执行性和当前统计/实现版本。最终提取逐节点拒绝混合阶段、current/baseline 身份和旧配方；对应独立负例仍在当前完整门内。 | 通过 |
| 取消、重入、错误与失败所有权 | 真实中断/原生错误、阶段重入及被吞掉的重入异常保持失败；先前完整阶段结果保留，未完成成本不发布，局部 scope 退出恢复剩余额度，失败 Engine 拒绝重用。工作及时间限制作用域均覆盖实际错误。 | 通过 |
| 冻结输入、配置预检、诊断与旧接口退出 | 六类非法产品策略在元数据回调前拒绝；后续非法成本目标也在上下文/工作前拒绝。调用方修改配置和回调修改阶段 ID/额度/目标/时间不改变已接受策略。StageInfo 只拥有纯值，不借用搜索对象。ID-only OptimizeStages 接口已替换，旧 stopped 标志已由明确原因替换。 | 通过 |

对应代码为 [SearchStage/Engine](../../../../../src/optimizer/cbo/engine/search_engine.cpp)、[MemoSearch/Job](../../../../../src/optimizer/cbo/search/memo_search.cpp)、
[SearchBudget/scope](../../../../../src/optimizer/cbo/search/search_scheduler.cpp)、[产品入口](../../../../../src/optimizer/cbo/optimizer/cost_based_optimizer.cpp)及[最终提取](../../../../../src/optimizer/cbo/engine/native_plan_selection.cpp)。
测试内容核对涉及 [Engine](../../../../../test/optimizer/cbo_search_engine.cpp)、[产品](../../../../../test/optimizer/cbo_optimizer.cpp)、[预算](../../../../../test/optimizer/cbo_scheduler.cpp)和[提取](../../../../../test/optimizer/cbo_plan_selection.cpp)。
旧 winner 失效、真实阶段规则和成本/时间停止分别验证同一核心分支的职责；不要求无意义的全笛卡尔组合，也不以只换编号的测试代替真实策略消费。

## 最终运行与身份

最近一次实际完整 `[cbo]` 为 **612/612、0 跳过、134 秒**，运行命令、原始日志哈希及硬件记录见[时间切片结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_5_stage_time_v1/result.json)。
159 份相关源码/测试、7 个运行文件和 21 份参考在完整门前后、独立存储合并后及本审计时均一致；原有 43 份工作文件保持。
五个阶段切片的功能 RED 分别为规则 2 测试/9 检查、工作额度 2/26、产品入口 2/46、成本目标 4/17、时间 4/19；已核对原始日志哈希与 Catch 功能失败，而非编译错误或温控中止。

本次没有生产代码或测试修改，未重跑行为测试。可从仓库根目录复核证据：

```bash
python3 dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_5_closure_v1/verify.py \
  --workspace .superpowers/sdd/gporca_alignment_a5_a6_plan --reference-root ../yihudb/optimizer
```

该命令核对当前指纹、测试注册及原始运行记录，不从名称或通过总数推导语义正确性；语义判定来自上表的代码与断言核对。
历史切片文档中的当时待办以本次关闭结论为准，不重新开启已完成项。

## 适配决定与范围

- 阶段探索集合与查询启用集合求交，所有原生物理实现工厂仍可用；不因规则分类与 GPORCA 不同而静默遗漏实现能力。
- 时间采用原生单调经过时间，含回调等待，适配参考的用户 CPU 时间；只约束可选工作且协作停止，不承诺强行打断回调或限定全部规划时间。
- 参考树声明成本目标谓词，但当前本地版本没有活跃消费路径；本实现按合同接入，有自己的原生执行证据，不将该参考树当作此路径的运行证明。
- 默认首阶段的 1/8、4096 是确定性搜索分配，性能和原生成本校准仍按原计划在 A6 验收。

本项不关闭 Task 6 的相关/CTE/重扫物化范围，或 Task 8–10 的全产品迁移、完整语义/资源/默认配置/性能验收及最终整分支 review。
A7 的独立来源/目标平台/依赖收尾保持；debug_enable_cbo 默认 false。
