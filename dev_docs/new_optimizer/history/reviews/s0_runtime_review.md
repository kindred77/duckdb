# S0 运行证据独立复核

- 日期：2026-12-04；只读复核，不改文件、不重跑构建或测试。
- 范围：[有效汇总](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/runtime_verified/summary.json)、原始结果/profile/schema/EXPLAIN、[派生分析](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/analysis.json)、测试日志、源码及构建身份和最终基线报告。
- 结论：运行证据复核通过，无运行验收阻塞；不代表新 CBO 已实现或已通过产品切换验收。

## 核验结果

- 19 个产品测试用例、811 条断言与六份运行日志及非空列表一致；13 项采集器自测通过。
- 独立重算全部 198 个结果集、154 份 profile、原生 schema、raw→summary 指标及中位数/MAD，均一致；报告 11 行实测数据与样本吻合。
- q03 为 `fact ⋈ (dim ⋈ small)`，q11 为 `(fact ⋈ dim) ⋈ small`；各 14 份实际执行 profile 均与对应 EXPLAIN 同形，两组结果匹配同一独立整数 oracle。
- CLI/unittest、fixture/cases 及 compile_commands 的 SHA256 一致；480/473 个全部/C++ 编译命令计数一致。C++17 实际选项拼写为 `-std:c++17`，473 条均含 `/Zc:__cplusplus`；没有 ORCA/GPOS/yihudb/Velox 编译路径。
- 有效目录 stderr 全空，失败首轮没有成功 summary，未混入有效样本。原生类型先校验，再针对 HUGEINT/UHUGEINT 转换 JSON 十进制字符串，没有将 VARCHAR 静默转换。
- q03/q11 顺序样本只能证明既有计划的可执行性，不能将时差称作新 CBO 收益。

## 计时范围修正

三顶层 timer 的作用域在 [ClientContext](../../../../src/main/client_context.cpp) 的 345–350、378–381 行和 [Planner](../../../../src/planner/planner.cpp) 的 66–74 行分开，可以逐样本相加，但不包含 parser。

本次 CLI 在 [shell.cpp](../../../../tools/shell/shell.cpp) 的 1097–1099 行先 `iterator.Peek()`，由 [statement_iterator.cpp](../../../../src/main/statement_iterator.cpp) 的 29–36 行解析，随后 59–60 行启动查询计时并另记 parser 时间。[QueryProfiler](../../../../src/main/query_profiler.cpp) 的 126–131 行启动 `query.total_time`，运行中重复 StartQuery 不重新计时；1228–1230 行最终化结束 timer，后续才做 JSON 序列化/写文件。

因此该指标包含后续绑定、优化、物理规划、执行及其中埋点，不含此前解析、CLI 启动/渲染及后续完整 profile 落盘。不能按另一个直接字符串 API 的入口外推本 CLI 的计时覆盖。此项及编译选项拼写已修正到 [基线报告](../../acceptance/s0_baseline.md) 和 [协议](../../baseline/protocol.md)。

未采集 RSS、未跑全量测试、未验证其他平台/扩展与真实分布式运行的限制均保留。
