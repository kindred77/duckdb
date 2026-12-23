# S1 Linux 验证证据

源代码起点 `5d895fe8229`；S1 验证时的产品源码与交接身份中的 8 个文件全部一致。独立构建目录 `build/reldebug`，GCC 13、C++17、RelWithDebInfo，静态扩展 core_functions/parquet/json/icu。后续 S2 修改另存阶段身份，不覆盖本证据。

## 构建与身份

- [source_identity.json](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s1_linux/source_identity.json)：8 个文件 LF 规范化哈希与交接逐项比较。
- [build_identity.json](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s1_linux/build_identity.json)：编译器、615 条 C++17 命令、真实 Memo 依赖与源码修改干跑。
- [configure.log](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s1_linux/configure.log)、[build.log.gz](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s1_linux/build.log.gz)、[all_targets.log](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s1_linux/all_targets.log)、[version.log](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s1_linux/version.log)：692 步构建和追加默认 all 目标均退出 0，原生版本 `v2.1.0-dev95019`。
- [incremental_deps.log](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s1_linux/incremental_deps.log)、[incremental_dry_run.log](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s1_linux/incremental_dry_run.log)：Ninja 追踪真实 `.cpp` / `.hpp`；仅临时更新源文件 mtime 运行干跑，随后恢复原时间与原字节。

## 定向验证

| 范围 | 用例 / 断言 | 结果 |
| --- | --- | --- |
| [cbo.log](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s1_linux/cbo.log) | 25 / 487 | 通过 |
| [remote_copy.log](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s1_linux/remote_copy.log) | 1 / 10 | 通过 |
| [metadata_old_readers.log](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s1_linux/metadata_old_readers.log) | 1 / 240 | 通过，约 1.3 秒 |
| [malformed_rle.log](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s1_linux/malformed_rle.log) | 1 / 75 | 通过，约 1.4 秒 |
| [HTTP 环境复核](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s1_linux/http_environment_recheck.log) | 34 / 2959 | 测试子进程移除代理变量后通过 |

三个历史异常在本机均未复现；不据此声称已查明或修复 Windows 原因。

## 默认回归

最终状态、确切命令、退出码、耗时和二进制哈希以 [verification.json](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s1_linux/verification.json) 为准，日志 [default_regression.log](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s1_linux/default_regression.log)。最终退出码 0，9309 个用例通过、218 个 require 跳过、19 个部分跳过，耗时 124 秒。

首轮失败完整保留：[状态](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s1_linux/verification_initial_failed.json)、[日志](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s1_linux/default_regression_initial_failed.log)。初始只构建 unittest/shell，缺少 loadable demo 扩展；继承的 `http_proxy` 末尾 `/` 使 HTTPParams 解析端口失败。补齐默认 all 目标后，测试子进程移除六种大小写代理变量；未改用户环境，也未修改产品 HTTP 行为或放宽测试。手工直连 HTTP 探针返回预期的 GitHub HTTP 301，34 个 HTTP 定向用例随后通过。

最终默认回归固定 8 workers、每批 10、600 秒批超时视为失败、零重试。仓库原生 require/mode skip 按日志记录；不删测试、不以首次失败中的通过片段拼接最终结论。未运行的配置、平台或 sanitizer 不外推通过。
