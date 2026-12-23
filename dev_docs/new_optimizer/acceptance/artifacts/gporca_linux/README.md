# Linux GPORCA 来源核对

## 本地来源身份

- 用户指定根：`/home/kindred/mywork/projects/cpp/yihudb/optimizer`。
- 父仓库：`git@github.com:kindred77/YihuDB.git`，HEAD `f5c4417fa73826bd8e9b3f1f11b44a7d88d62af3`。
- `git status --short -- optimizer` 无输出。
- `CMemo.cpp` 在该路径的最近提交为 `e3669ff9b9625ac851afb0eb3628fff0895034cf`，描述为迁移 optimizer 目录。
- 以上固定本地参考版本，不把 YihuDB commit 当作纯上游 ORCA commit。

## 文件指纹与使用

[source_comparison.json](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/gporca_linux/source_comparison.json) 记录 S0 的全部 56 个来源文件、本机原始字节哈希及比较结果。26 项相同，30 项不同；LF→CRLF 后仍未匹配。后续使用对应机制时按本机源码重新审计，不将旧文件行号或旧哈希作为本次迁入的证据。

当前只读取框架机制，尚未复制衍生产品代码。每次实际迁入同步登记原路径、原哈希、目标路径、复用部分、切断依赖及适用版权；保留修改说明。新 CBO 继续使用 DuckDB 原生算子/规则及 C++17，不链接整套 gpopt/gpos/naucrates。

## 许可证据

父仓库根 `COPYRIGHT` 明确标识 Greenplum Next Generation Query Optimizer (GP-ORCA)，声明 Pivotal 2004–2015 版权及 Apache License 2.0。该文件最近提交 `a4cd966948913b1f02300e778b50c9481a2ad651`（`init`）。

| 保存件 | 来源 | SHA-256 |
| --- | --- | --- |
| [COPYRIGHT](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/gporca_linux/source/COPYRIGHT) | 本机父仓库根原始字节 | `d5e142ad646b17e279fd4dfbb1e034a8e195e486c7b3f5672d06b2881618255d` |
| [LICENSE-2.0.txt](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/gporca_linux/source/LICENSE-2.0.txt) | [Apache 官方全文](https://www.apache.org/licenses/LICENSE-2.0.txt) | `cfc7749b96f63bd31c3c42b5c471bf756814053e847c10f3eb003417bc523d30` |

本地 optimizer 核心中未发现单独 NOTICE；这仅描述本地来源树，不声称上游所有发行版本均无 NOTICE。若后续引入其他来源或发现附加声明，须同步保存。实际衍生文件保留其原始版权、适用归属及显著修改说明；发布前审计将所需声明和完整许可纳入产品分发，不以本证据目录替代最终分发登记。
