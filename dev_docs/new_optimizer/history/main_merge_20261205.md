# 2026-12-05 main 更新与合并

## 提交与工作区

- 原 main：`27798ef82f0b356d1f0b8f352e1208db99b99483`。
- 本次获取的 main：`68f07121dea12e1fd5abb4ae9d8b7fda20dab91a`。
- 当前专项分支：`cbo_20261204`；合并提交：`98c7552e406c91d1f59e5c760bafaf662ecdfc00`，父提交为原专项 `53edefdb7e5` 和上述 main。
- main 本次前进 431 个第一父链提交；计入合并历史共 2336 个提交，2463 个文件变化。
- 原有专项未提交改动已恢复。恢复时校验 221 个路径：219 个 SHA 完全相同，另两个文件仅叠加主线兼容适配；无文件缺失、无未合并索引项。
- 两个整合文件为 `src/optimizer/cbo/statistics_provider.cpp` 和 `src/optimizer/pushdown/pushdown_get.cpp`。完整恢复记录和构建日志位于本机忽略目录 `build/cbo-progress/main_merge_20261205_v1/`。
- 备份 stash `9ccab5f2ba6b80fe3f12ed799d40e14494c79bf6` 暂留作恢复备份；未推送远端，也未改变 origin URL。

## 主线更新重点

- Join 基数估计按谓词实际生效阶段建模，区分 join 输出和后置过滤，延后 join-region 准备，保留原始基数点和上界；包括 `68f07121dea`、`8cf628aab11`、`3f7919d1a31`。
- 统一扫描过滤消费者和分区统计，扩展并行 Parquet read-ahead/affinity、驻留缓存和 NUMA 分配；包括 `77bccb899b2`、`fdf2b75c030`、`9e46e0a0eca`。
- `f5af6612fe9` 汇入一批错误结果、内部错误、越界读及挂起修复，涉及存储/WAL、ASOF/SEMI/ANTI、DISTINCT/grouping sets、window、优化器、CSV/Parquet 和 JSON。
- 函数与类型包括 `variant_structure`、十进制/宽数值运算、函数反序列化 collation、volatile CASE 单次求值和 JSON 行为修正。
- 基础设施包括 HTTP 错误类型分离、C API v2/C++ API 扩展、公共头依赖精简及新的测试扩展/脚本运行入口。

## 冲突与兼容处理

6 处文本冲突均已解决：

| 文件 | 整合方式 |
| --- | --- |
| `src/execution/physical_plan/plan_limit.cpp` | 使用主线递归规划与原生 OFFSET 告警，同时保留固定 CBO 构造的共用验证入口。 |
| `src/execution/physical_plan_generator.cpp` | 保留主线局部 repeatability、逻辑属性缓存及作用域，在递归构造中接入已选 CBO builder。 |
| `src/include/duckdb/optimizer/join_order/query_graph_manager.hpp` | 保留新的阶段统计投影和重建接口，同时保留 CBO 的只读 enumeration 准备入口；移除已废弃声明。 |
| `src/include/duckdb/optimizer/relation_statistics/relation_statistics_helper.hpp` | 保留 NodeStatistics 上界、条件化过滤接口，并提供分区行数覆盖参数。 |
| `src/optimizer/relation_statistics/relation_statistics_scan.cpp` | 权重行数在应用过滤域前生效，保留主线的新统计与过滤域实现。 |
| `src/main/client_context.cpp` | 保留 CBO 客户端编译入口，接受主线移除 ExtractPlan 公共 API 的决定。 |

另外适配 CBO 的 `CardinalityValue` 数值边界、`unique_keys`、TransactionContext 查询身份和 CTE dependency 清理接口；补齐 PREPARE rebind 检测的静态方法限定。逻辑检查测试迁到测试内部辅助函数，没有重新引入上游删除的公共 API。

首次完整构建后，定向回归在测试发现阶段报 `SQLLogicTestRunner` RTTI 未定义，实际执行用例为 0。
主线拆分后的测试扩展隐藏了该类，而专项 `RuleSQLRunner` 仍继承它；因此测试 bundle 显式纳入
`test_sqlite_runner` 对象及其 RE2 依赖，避免依赖另一个扩展的私有符号。失败日志和运行产物指纹保留为
`build/cbo-progress/main_merge_20261205_v1/merge_targeted_tests_result.json`。

## 验证边界

- 合并源码的 CBO 核心对象编译通过。
- 冲突涉及的 physical-plan、execution、main、relation-statistics 和 join-order 共 5 个核心对象目标编译通过。
- 合并源码的 19 个 CBO 测试对象编译通过。
- 恢复专项未提交改动后，CBO 核心对象再次编译通过。
- 完整 DuckDB shell、C++ 测试 bundle 和测试运行扩展均构建通过。最终同步构建包含 `shell`、`test_loadable_extension` 和 `duckdb_tests_loadable_extension`。
- 中间发现 shell 的版本标识仍为合并前 `53edefdb7e`，测试发现明确拒绝加载新版本 bundle；同步重建后 `pragma_version()` 返回 `v2.1.0-dev97358` / `98c7552e40`。版本不一致阶段没有执行用例，相关日志保留为 v2，未算作通过。
- 新基线定向回归：`[cbo_client]`、`[cbo_statistics]`、`[cbo_sql_driver]` 和 `test/sql/order/test_limit.test`，23 个用例通过、0 跳过，退出码 0。覆盖合并适配涉及的客户端逻辑检查、PREPARE、统计接口和测试驱动，以及 LIMIT 行为。
- 最终记录为 `build/cbo-progress/main_merge_20261205_v1/merge_targeted_tests_v4_result.json`；测试前后 wrapper、shell、libduckdb、test 扩展、C++ 测试 bundle 共 5 个运行产物 SHA 一致。该记录仅用于本次合并的定向验证，不替代完整 P0 产物清单或全量回归。
- 合并前的 9565 默认用例、281 CBO 用例和性能日志仍为历史证据，不能证明新 main 基线通过。P0–P4 尚未关闭；新测试运行结构要求后续验证器同时绑定测试扩展/测试 bundle 等运行产物。
