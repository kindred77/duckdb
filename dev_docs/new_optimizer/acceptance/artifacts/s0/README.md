# S0 证据索引

- [构建配置](configuration.json)、[产品源码身份](source_identity.json)、[二进制身份](binary_identity.json)：当前原生 DuckDB，未包含新 CBO。
- [产品测试](tests.json)：19 个用例、811 条断言；相邻 `*_list.log` 为非空列表，实际运行日志均单独保留。
- [采集器自测](collector_tests.log)：最终 13 项通过；`collector_*_before.log` 是修正前的失败回归证据。
- [有效运行上下文](runtime_verified_context.json)、[有效运行日志](runtime_verified_collection.log)、[有效汇总](runtime_verified/summary.json)、[派生指标与计划比较](analysis.json)。
- `runtime_verified/` 是唯一有效采样目录：11 case、198 次结果校验、154 份 profile，另含 schema/EXPLAIN/原始输出。
- `runtime/`、[首次运行日志](runtime_collection.log) 和 [首次上下文](runtime_context.json) 属于 HUGEINT JSON 表示导致的失败首轮，没有成功汇总，不纳入有效指标。
- [语料表示修订](oracle_format_revision.json) 与 [首次 cases](runtime_attempt1_cases.json) 证明补充类型元数据前后 SQL/设置不变；规范化不修改原始 stdout。
- [CLI 环境探针](agent_environment.json) 对照强制 agent 环境与显式关闭：本探针的 JSON 结果相同，显式关闭消除了环境触发的启动诊断。
- [日志归档指纹](log_archives.json) 记录三个大构建日志的压缩/原文 SHA256。`.log.gz` 为标准 gzip、时间戳固定为零；原始 `.log` 留在本地并被此目录 `.gitignore` 排除。其余小日志直接保留文本。
- `manifest.json` 为本目录可交付文件的字节数和 SHA256，不包含其自身及三个未压缩大日志。二进制、数据库与 CMake cache 留在仓库 `build/`，不纳入文档交付。

指标单位与计时边界以 [基线协议](../../../baseline/protocol.md) 和 [综合验收](../../s0_baseline.md) 为准；两 cohort 为同进程重复窗口，没有新优化器 A/B 收益结论。
