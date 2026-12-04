# S1 证据索引

本目录记录 S1 原生 Memo 的实际验证，S0 目录保持历史原样。

- `cbo_tests.log`：最终 `[cbo]` 用例及断言。
- `build.log`：最终 MSVC C++17 构建。
- `review_red.log` / `review_green.log`：整体审查发现的四个失败断言及修正验证。
- `guards_red.log` / `guards_green.log`：相关作用域、输入类型及不可复制 bind data 的拒绝条件。
- `opaque_red.log`：opaque scan 状态拒绝的修正前证据。
- `first_tests.log`：首轮已规范化组漏检 mapping 的失败证据。
- `incremental_deps.log`、`msvc_prefix.json`：本机 unity 依赖追踪修复的验证。
- `identity.json`、`static_checks.json`、`manifest.json`：本机源码/二进制身份、静态检查与证据字节校验。
- `regression_interrupted.log/json`：最终 8-worker 默认回归，用户要求换机而中止；不代表完整通过。
- `optimizer_regression_interrupted.log`、`batch1_interrupted.*`、`workers4_interrupted.*`：此前中断尝试，仅保留过程证据。
- `incremental_dry_run.log`：修改真实源文件后计划重编译的依赖验证。

原生结果、构建选项和未测范围以 [S1 验收](../../s1_memo.md) 为准。日志按原始字节保存，Git 不做换行归一化。
