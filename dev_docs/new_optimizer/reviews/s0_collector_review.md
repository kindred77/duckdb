# S0 基线采集器独立审查

- 日期：2026-12-04；范围：baseline 下的采集器、测试、固定语料和协议。
- 独立审查者只读；未构建数据库或运行基线。

| 发现 | 修复 | 本轮验证 |
| --- | --- | --- |
| `mode='detailed'` 在当前源码会发弃用警告，与 warnings_as_errors 冲突 | 删除该参数，使用原生默认详细采集和 canonical metrics | SQL 生成断言修复前失败，修复后通过；未更改原生设置实现。 |
| CLI 会读取用户初始化文件，影响 optimizer/metrics 配置 | 运行与版本检查均使用 `-no-init` | 独立 CLI 参数断言先失败后通过。 |
| TimeoutExpired 使 stdout/stderr 尚未落盘就退出 | 保存异常附带的部分输出，再报告超时失败 | 注入 TimeoutExpired，验证保存内容；修复前不满足合同，修复后通过。 |

审查核对 11 个 SQL 与整数 oracle 一致，每 case 为 2×(2 warmup+7 measured)=18 个查询结果、14 个 profile。原生 disable_profiling 生命周期不覆盖前一 SELECT profile。JSON 指标路径与当前原生 schema 对应；实际运行仍须在当前构建产物上验证。

最终采集器自测命令：`python dev_docs/new_optimizer/baseline/test_runner.py`，10 tests / OK。没有因此声称数据库基线已运行或新 CBO 已具备功能。
