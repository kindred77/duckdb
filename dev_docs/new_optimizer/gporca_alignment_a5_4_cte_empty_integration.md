# A5.4：空人口切片与通用 profiler 更新的集成验证

更新：2026-12-10。状态：**集成构建及完整当前 CBO 已通过**；Task 6 与完整 A5/A6 仍未完成。

## 触发与实际范围

空人口切片 `a1624b305c2` 的[原始验证](gporca_alignment_a5_4_cte_empty_population.md)已通过：新增 1 项与不重叠的 CTE 联动 37 项，168 次新增实际执行。
合并独立 Rocks 更新后，第一次 push 遇到远程继续前进；随后审阅并正常合并 `be6fea40c56`，核心集成点为 `65e0d3833fb`。

该提交同时修改通用 OperatorMetrics 的布局与 query_profiler.cpp：增加 counter snapshot/totals 所有权、刷新和合并入口。
虽然当前 Rocks 构建选项为 OFF，这两个通用源文件仍影响当前执行器 ABI，必须重新构建运行文件后再验证集成。
原有 159 文件身份已含 query_profiler.cpp，本次补入 profiling_node.hpp，形成新的 160 文件源码身份。
本次完整门的理由是通用 ABI/执行路径变化，未因纯禁用扩展更新机械重跑验收。

## 新纪元证据

[构建/运行结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_empty_integration_v1/result.json)与[身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_empty_integration_v1/identity.json)。

- 86 个构建目标全部完成，返回 0，未触发温控中止；源码构建后再启动运行验证。
- 完整当前 `[cbo]` **613/613、0 跳过、152 秒**，含新增空人口用例的 144 次固定根与 24 次正常客户端执行。
- 160 份相关源码/测试、7 个运行文件和 21 份参考在运行前后完全一致；原有 43 份工作文件保持。
- 构建后又合并 `704f3c657e1` 的五个禁用 Rocks 路径，核对无冻结源码或保留文件重叠；完整门实际运行于 `71eb1cc22e7`。

没有同时启动编译与测试，没有将原空人口切片的旧 38 项记录改写为 profiler 新纪元证据。
本轮不另跑已被完整门覆盖的 38/37 项，也不重复默认/配置/性能或禁用 Rocks 门。

本结果证明当前 CBO 集成范围，不宣称存储/profiler 子系统的全部功能验收，也不代替 A6 完整产品验收。
Task 6 的相关统计、重扫/物化及剩余生命周期要求继续审计；A5.5 保持已验收，Task 8–10 开放。
