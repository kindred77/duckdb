# S0 基线与综合验收

- 日期：2026-12-04；分支：`cbo_20261204`
- 当前状态：S0 已完成验收；未启动 S1，未修改产品代码。
- 文档/构建版本：`fc61e3e74b73244d68c29795d911be62215eeb92`；产品源码内容对应 `27798ef82f0b356d1f0b8f352e1208db99b99483`。
- 关联：[执行记录](s0_progress.md)、[基线协议](../baseline/protocol.md)、[实施方案](../history/implementation_plan.md)。

## 1. 现场与身份

当前 checkout 为用户建立的专项分支，起始工作区仅有既有未跟踪 `third_party/my_gporca/`。本阶段不修改产品源码和参考树，不新建 worktree。新 CBO 尚未实现，所有运行验证针对既有 DuckDB。

可核实环境：Windows 11 build 26200、x64、18 个逻辑处理器、物理内存 33,799,254,016 字节；系统返回 CPU 标识 `Intel64 Family 6 Model 170 Stepping 4, GenuineIntel`。CIM 查询不可用；随后读取只读处理器注册表得到型号 `Intel(R) Core(TM) Ultra 5 125H`，并非按架构编号推测。CMake 3.30.9、MSVC 19.44.35222、Ninja、C++17。

旧 `cmake-build-debug-mingwgcc/duckdb.exe` 报告源码 `e5901e0bba`，不是当前基线，因此不用于当前正确性/性能结论。旧 `build/` 包含历史 GPORCA/xerces cache 以及 MSVC+mold 混合配置；不能把这些历史 cache 当当前源码构建成功证据。

## 2. 构建尝试和处理

| 尝试 | 实际结果 | 证据/处理 |
| --- | --- | --- |
| 加载 VS developer environment 后构建旧 `build/` | CMake try_compile 拒绝 `LINKER_TYPE=mold` | [原始日志](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/build_msvc.log)；不修改产品 CMake，不复用污染缓存。 |
| 独立 `build/s0-msvc-release` 配置 | 初始 MSVC Debug try_compile 的 PDB manager 错误 C1902 | [日志](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/configure_clean.log)；编译器身份测试已能生成可执行文件，失败集中在带 `/Zi` 的 debug probe。 |
| 同独立目录指定 Release try_compile | 配置和生成成功；CMake 配置 244.8s、生成 51.7s | [日志](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/configure_release_probe.log)；`CMAKE_TRY_COMPILE_CONFIGURATION=Release`，未修改源码或绕过编译器检测。 |
| 首次以 `--parallel 2` 构建当前源码 | 失败：core_functions holistic unity 单元 C2665 | [失败日志](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/build_clean.log.gz)；`mode.cpp` 的 nullptr 被 skiplist 兼容宏替换为整数，原因为 MSVC 的旧 `__cplusplus` 报告值。 |
| 语言宏最小复现 | 未加 `/Zc:__cplusplus` 两个断言失败，增加后编译通过 | [探针](../../../scripts/new_optimizer/baseline/msvc_standard_probe.cpp)、[before](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/standard_probe_before.log)、[after](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/standard_probe_after.log)，退出码 2→0。 |
| 一致启用 `/Zc:__cplusplus` 重建 | 成功，shell 与 unittest 均已链接；完成 177/480 后主动中断，以并发 4 完成余下 303 项 | [配置日志](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/configure_standard_macro.log)、[并发 2 日志](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/build_standard_macro.log.gz)、[续建日志](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/build_standard_macro_parallel4.log.gz)；此前 holistic 单元在本轮成功编译，不修改产品源码或 unity 生成内容。 |

复现配置需先加载 `C:/software/vs2022/Professional/Common7/Tools/Microsoft.VisualStudio.DevShell.dll`，调用 `Enter-VsDevShell -VsInstallPath C:/software/vs2022/Professional -SkipAutomaticLocation -DevCmdArguments '-arch=x64 -host_arch=x64'`，再执行：

```powershell
cmake -S . -B build/s0-msvc-release -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_TRY_COMPILE_CONFIGURATION=Release -DCMAKE_CXX_STANDARD=17 '-DCMAKE_CXX_FLAGS=/DWIN32 /D_WINDOWS /EHsc /Zc:__cplusplus' -DCMAKE_MAKE_PROGRAM=C:/software/msys64/mingw64/bin/ninja.exe -DCMAKE_LINKER_TYPE=DEFAULT -DENABLE_SANITIZER=OFF -DENABLE_UBSAN=OFF -DBUILD_UNITTESTS=ON -DBUILD_SHELL=ON '-DSKIP_EXTENSIONS=parquet;json;icu'
cmake --build build/s0-msvc-release --target shell unittest --parallel 4
```

实际先尝试 `duckdb unittest`，遇到语言宏失败后重新配置并构建 `shell unittest`；`duckdb` 是库目标，shell 才生成根目录的 CLI。增量重配置时保留原 CMAKE_CXX_FLAGS 并追加 `/Zc:__cplusplus`；上面的全新目录命令显式保留 Win32/EHsc 等基础标志。最初并发 2；确认仍有约 19.6 GiB 可用内存后主动中断，使用相同配置并发 4 续建，复用已完成对象。Release 用于优化执行基线及避免 PDB 符号开销。未运行 Linux、MinGW 当前源码、RelWithDebInfo 或 sanitizer 验收；不能据本构建扩大平台/配置通过范围。

此处的宏行为也与 [Microsoft `/Zc:__cplusplus` 官方说明](https://learn.microsoft.com/en-us/cpp/build/reference/zc-cplusplus?view=msvc-170) 一致：仅选择 `/std:c++17` 不会自动更新该兼容宏，显式启用后才报告对应的 C++17 值。本地修正的依据仍是源码 guard、失败实例化链及实际 probe 的 2→0 结果。

最终 CLI 为 `v2.1.0-dev95016 (Development Version) fc61e3e74b`，42,491,392 字节，SHA256 为 `67043397b3670e55da839df026f8a50da92f4e67621066eea3cb6390595f8b6d`，静态链接原生 DuckDB。473 个 C++ 编译命令均使用 C++17（实际拼写 `-std:c++17`）和 `/Zc:__cplusplus`，编译路径没有 ORCA/GPOS/yihudb/Velox。完整身份见 [二进制](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/binary_identity.json)、[配置](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/configuration.json) 和 [产品源码](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/source_identity.json)。这些是既有 DuckDB 基线证据，不是未来新 CBO 的去依赖验收。

## 3. 静态交付与重要发现

| 交付 | 已核实内容 | 状态 |
| --- | --- | --- |
| [规则清单](../reference/rule_inventory.md) | 59 个顶层 pass 调用点、53 种类型、39 个表达式规则，以及未包裹步骤和 Join 机制 | 源码审计完成；运行覆盖待本基线和后续阶段分别验证。 |
| [物理能力清单](../reference/physical_capabilities.md) | 67 个分派 case、54 个 plan 文件均有归属；区分 63 个原生分派与 4 个拒绝路径 | 源码审计完成；不能把源码分派计数当全部算法组合已执行。 |
| [接口合同](../reference/interface_contracts.md) | 执行/诊断入口、列身份、所有权、规则/属性/成本、hook/facade/adaptive 与预算 | 已形成合同，独立审查发现项已修正并复核；不代表产品接口已实现。 |
| [迁移清单](../reference/migration_map.md) | 机制及 GPOS 替代，56 个来源文件 SHA256，ORCA/MD/项目依赖切断 | 静态审计完成；原始完整许可/NOTICE 与可靠 ORCA commit 未提供，保留首次源码迁入前证据门。 |

S0 修正了设计中的一个事实表述：当前聚合框架有 COST_BASED 接口，但内置注册仅发现 mode/entropy/histogram 的 MANDATORY 使用，不能把 bool 回调接口当作已有内置成本改写案例。

另有已有原生代码的静态能力差异：RIGHT_ANTI 到 piecewise merge 的 planner 门与执行 switch 不完全对应。该项尚未复现，保留在物理清单，不声称该组合可执行，也不在 S0 修改其代码。

## 4. 基线语料和采集工具

采用 [冻结协议](../baseline/protocol.md)、[SQL 数据生成](../../../scripts/new_optimizer/baseline/fixture.sql)、[11 个固定 case](../../../scripts/new_optimizer/baseline/cases.json) 和 [采集器](../../../scripts/new_optimizer/baseline/run_baseline.py)。默认/关闭 Join 重排的两个既有方案用于验证同语义方案的基线，不代表新优化器收益。

现有 `scripts/run_benchmark.py` 只抽 CLI timer，不能同时校验每次结果、源码版本和原生阶段 profile；`scripts/test_benchmark_sql_runner.py` 主要作全目录崩溃检查。因此本专项增加最小 CLI 采集器，不引入数据库 API 或性能系统。独立审查修复了弃用 profiling mode、用户 init 污染和超时证据丢失；运行时还显式关闭 agent 模式，并修正 HUGEINT 的 JSON 表示假设。最终 [13 项工具自测通过](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/collector_tests.log)，与数据库产品测试分开计数。

首次采样在 q02 被 oracle 拒绝：原生 CLI 把 `HUGEINT` 值输出为十进制字符串。保留 [失败日志](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/runtime_collection.log)、[失败上下文](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/runtime_context.json) 及 `runtime/` 原始证据，不并入有效样本。采集器补充原生 DESCRIBE 校验，仅允许已确认 HUGEINT/UHUGEINT 的列按精确整数解析；不会静默转换 VARCHAR。补充类型元数据前后的 SQL、设置和采样次数未改变，见 [修订指纹](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/oracle_format_revision.json)。

有效采样使用全新数据库 `build/s0-baseline-data/baseline-verified.duckdb`，结束全部编译和测试后静置 88.209 秒，见 [运行上下文](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/runtime_verified_context.json)。实际采集命令：

```powershell
python -X utf8 scripts/new_optimizer/baseline/run_baseline.py --shell build/s0-msvc-release/duckdb.exe --database build/s0-baseline-data/baseline-verified.duckdb --output build/new_optimizer/acceptance/artifacts/s0/runtime_verified --expected-version fc61e3e74b
```

最终 [汇总](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/runtime_verified/summary.json) 与 [运行日志](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/runtime_verified_collection.log) 完整：11 case、198 次结果校验、154 份 profile，列名/类型/顺序均符合固定合同。每个 case 的 SQL、stdout/stderr、schema、EXPLAIN 和逐次 profile 均保留。重放应使用协议中的全新路径，不能覆盖本次证据。

## 5. 定向产品测试

使用 `build/s0-msvc-release/test/unittest.exe`。每个筛选先 `--list-tests` 确认非空再运行；该 runner 的列表命令退出码为匹配用例数，14/1 不是运行失败。全部实际测试命令退出码为 0，详见 [命令与计数](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/tests.json)。

| 筛选/文件 | 用例 | 断言 | 日志 |
| --- | ---: | ---: | --- |
| `[optimizer][aggregate_rewrite],[optimizer][join_order]` | 14 | 354 | [运行](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/optimizer_cpp.log) |
| `test/optimizer/partial_aggregate_pushdown.test` | 1 | 324 | [运行](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/partial_aggregate.log) |
| `test/sql/prepared/prepared_select.test` | 1 | 11 | [运行](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/prepared_select.log) |
| `test/sql/prepared/prepared_stale_statistics.test` | 1 | 72 | [运行](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/prepared_statistics.log) |
| `test/sql/explain/test_explain_table_scan.test` | 1 | 4 | [运行](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/explain_scan.log) |
| `test/sql/cte/test_cte.test` | 1 | 46 | [运行](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/cte.log) |
| 合计 | 19 | 811 | 全部通过，未运行全量 suite。 |

这批验证针对当前原生实现，不代表清单内全部规则、类型和算法组合已执行。

## 6. 实测基线与两个可行方案

下表两个数分别为 cohort 1/2；时间单位毫秒，buffer 单位 MiB。规划时间先逐次相加 `planner.total_time + optimizer.total_time + physical_planner.total_time`，再求中位数/MAD，不将各阶段中位数相加冒充整体中位数。该合成不包含 parser 计时，不能称为全部 SQL 编译墙钟。完整分阶段值、规划噪声和原始测量见 [原始汇总](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/runtime_verified/summary.json) 与 [派生分析](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/analysis.json)。

| case | 规划中位数 | 总查询中位数 | 总查询 MAD | 总查询噪声 | buffer 最大值 |
| --- | ---: | ---: | ---: | ---: | ---: |
| q01 scalar | 0.123 / 0.121 | 0.193 / 0.194 | 0.003 / 0.004 | 0.004 | 0.250 |
| q02 filter | 0.310 / 0.358 | 1.069 / 1.136 | 0.041 / 0.008 | 0.066 | 0.781 |
| q03 join order | 0.868 / 0.876 | 3.046 / 2.901 | 0.183 / 0.245 | 0.245 | 9.093 |
| q04 aggregate | 1.218 / 1.398 | 5.054 / 5.776 | 0.098 / 0.362 | 0.722 | 5.133 |
| q05 small range | 0.937 / 0.886 | 2.355 / 2.168 | 0.273 / 0.102 | 0.273 | 1.532 |
| q06 interval | 1.893 / 2.258 | 7.426 / 7.960 | 0.450 / 0.877 | 0.877 | 3.355 |
| q07 TopN | 1.612 / 1.441 | 8.824 / 7.029 | 0.870 / 0.382 | 1.795 | 2.656 |
| q08 CTE | 4.148 / 4.028 | 10.645 / 11.027 | 0.466 / 0.942 | 0.942 | 5.070 |
| q09 nested | 1.664 / 1.628 | 2.281 / 2.155 | 0.083 / 0.084 | 0.126 | 0.250 |
| q10 table function | 1.180 / 1.299 | 1.731 / 2.196 | 0.049 / 0.112 | 0.464 | 0.250 |
| q11 join control | 2.914 / 2.849 | 11.117 / 10.433 | 0.604 / 0.470 | 0.684 | 9.152 |

噪声取两个 MAD 与 cohort 中位数差的最大值。TopN 的两窗口中位数相差约 1.795ms，说明不能把微型语料的单次时差直接当收益。buffer 峰值最大为 9,596,312 字节；全部临时数据峰值为 0。本轮未采集 RSS，不据 buffer 指标声称 RSS 无退化，也不以未 spill 验收 spill 能力。

q03 与 q11 使用同一 SQL，仅 q11 在独立 case 进程关闭 join_order/build_side_probe_side。原生 EXPLAIN 和两组各 14 份 profile 均确认：

- 默认：`fact ⋈ (dim ⋈ small)`；代表样本的内层 Hash Join 产生 100 行，外层 20,000 行。
- 控制：`(fact ⋈ dim) ⋈ small`；代表样本的内层和外层 Hash Join 各产生 20,000 行。

两者各 18 次结果均匹配同一独立 oracle；剥离投影包装后仍是不同的 Join 子树，区别不只在估计字段，见 [计划核对](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/analysis.json)。这是两个既有合法方案的证据；q03/q11 顺序采集没有 ABBA 随机化，不能据时差比值声明新 CBO 收益。现有 EXPLAIN 不提供未来统一模型的候选成本轨迹，不填入虚构成本。

本 CLI 的总查询计时在 parser 完成后启动，覆盖绑定/优化/物理规划/执行及其中埋点开销；不含此前 parser、CLI 启动/渲染或计时结束后的完整 profile 序列化/落盘，不称纯执行或完整端到端墙钟。本轮只有同版本 A/A，不是新优化器 A/B。Windows MSVC Release/core_functions 是已验证范围；Linux、RelWithDebInfo、sanitizer、其他扩展、全量回归及真实多机执行均未验收。

## 7. S0 退出门

| 条件 | 当前判定 |
| --- | --- |
| 原生 pass、物理选择及全部规划入口均有归属 | 静态清单覆盖并经独立复核；不等于全部组合已执行。 |
| 无第二套 operator/Catalog，C++17/原生设施替代边界清楚 | 合同与机制映射已复核，产品代码未改。 |
| 当前源码二进制可运行，身份可复核 | 构建成功，版本/SHA256/编译选项与产品源码身份已记录。 |
| 固定 SQL 每次结果、物理计划与 profiler 指标可复现 | 11 case、198 次结果、154 份 profile 完整；失败首轮排除。 |
| 至少两个真实可行方案参加同语义对照 | q03/q11 的实际 Join 形态不同，结果一致。 |
| 规划、总查询时间、内存和噪声比较口径已提前冻结 | SQL/规模/次数/门限未变；JSON 表示修订另有指纹，实际数据已记录。 |
| 独立审查、链接/清单/源码身份检查通过 | [静态复核](../history/reviews/s0_static_review.md)、[运行复核](../history/reviews/s0_runtime_review.md) 和 [交付核验](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/verification.json) 通过。 |

S0 已收口，不自动进入 S1。许可来源与 ORCA commit 的证据门、未复现的 RIGHT_ANTI 能力差异以及完整规则覆盖仍按各清单保留到相应后续阶段，不把本次小基线当产品切换门。
