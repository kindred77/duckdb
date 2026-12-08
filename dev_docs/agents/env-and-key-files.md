# 实际开关与关键文件附录

2026-12-08；产品代码迁移初期，当前没有本迁移新增的产品环境开关。不复制旧开关总表作为当前合同。

新增/修改/删除环境、SQL或构建能力开关，同步名字/消费位置、默认、作用阶段、合法值、scope/生命周期、规划捕获/重放、回退与验证范围。规划有效值优化前固定，不执行初始化时重新读环境改变已选计划。

诊断/实验探针默认关闭、不污染SQL结果；永久设置按真实合同注册。已删/未实现变量不列为有效，测试/历史单标。优先原生设置/配置设施，不另造解析器或用静默fallback掩盖错误。旧GPORCA_*/VELOX_*/YIHUDB_*只在代码实际迁入并重新确认后逐项登记；不假造旧lint脚本。原生DuckDB全量设置仍以其源码注册/专题文档为准，不维护第二份副本。

| 入口 | 用途 |
| --- | --- |
| [根AGENTS](../../AGENTS.md) | DuckDB编码/Vector API/导航 |
| [通用规范](AGENTS.md) | 产品、性能、资源、回归与提交 |
| [现场附录](build-and-sites.md) | 硬件/路径/构建 |
| [条款映射](migration-map.md) | 源规则处置 |
| [迁移主跟踪](../yihudb_migration/主跟踪文档.md) | 当前状态/计划/证据 |
| [新优化器入口](../new_optimizer/README.md) | 独立专项有效入口，不复制进度 |

原生测试/扩展入口按test/CMakeLists.txt、extension/extension_build_tools.cmake、scripts/ci/run_tests.py核对。改API/状态机/依赖/开关同步专项合同/证据，不把任务进度写进本规则。

| 当前产品入口 | 默认与生命周期 | 消费位置与合同 |
| --- | --- | --- |
| `BUILD_YIHUDB_PROGRAMS` | OFF；CMake配置期 | 根CMake、program/及test/program/；显式开启MySQL程序和相关原生bundle，关闭时不引入该依赖闭包 |
| `SET [SESSION] autocommit` | true；每个MySQL会话 | DuckDbSession按原生SET AST处理字面量0/1/boolean；模式跨COMMIT保留，事务仍由原生Connection执行；GLOBAL/不支持表达式明确拒绝，其他SET仍走原生注册表 |
| `DATABASE()` | 每个MySQL会话的临时原生macro | 调用`current_schema()`读取真实选中schema；`current_database()`继续表示DuckDB catalog；不改写SELECT文本，不覆盖持久catalog中的函数 |
