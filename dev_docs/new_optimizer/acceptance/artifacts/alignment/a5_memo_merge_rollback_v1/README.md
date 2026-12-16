# Memo 按需回滚对照

Linux reldebug，A 为 3096685e03a 的 Memo，B 采用同一工作区的按需回滚实现。
同一探针按 A1、B1、B2、A2 串行运行，限制在两个核内，持续监测温度。
动态库通过 LD_LIBRARY_PATH 选择，已用 ldd 和 RebuildExpressionIndex 符号核对。

每次新建 Memo，计时范围仅包含一次 MergeGroups。groups 构造 N−1 个无关常量投影，
将一个额外等价投影并入第一个投影。members 在同组登记 N 个不同表号的等价投影，
再并入额外等价投影。表号可能引入别名组，N 表示投影数。构建和归并后的成员数、代表组校验均在计时外。

原始 TSV 以纳秒计。每轮每种输入去掉 repeat=0，余下 11 条。每侧合并两轮 22 条取中位数。

| 输入 | N | A1 | B1 | B2 | A2 | A 合并 | B 合并 |
|---|---:|---:|---:|---:|---:|---:|---:|
| groups | 128 | 305590 | 27632 | 27324 | 51005 | 193067.5 | 27510.5 |
| groups | 1024 | 2189658 | 199536 | 196085 | 368892 | 576792.5 | 198922.5 |
| groups | 4096 | 1634406 | 869133 | 893640 | 2209187 | 1713047.5 | 875969 |
| members | 128 | 48867 | 31145 | 30439 | 48833 | 48850 | 30800 |
| members | 1024 | 345797 | 231458 | 230121 | 345527 | 345778 | 231371.5 |
| members | 4096 | 1660801 | 990766 | 1004835 | 1665244 | 1663022.5 | 993196.5 |

groups 在 128 和 1024 下的两轮 A 相差很大，不据此估算收益。
4096 下 groups 和 members 的中位耗时分别下降约 49% 和 40%。
本探针未传中断回调，未覆盖高扇出失效、深层同余闭包、峰值内存或端到端查询。

从仓库根目录编译。先分别保存两版动态库到独立目录，按上述次序在温控环境逐次选择库并记录标准输出。

```bash
c++ -O1 -g0 -DNDEBUG -std=c++17 -Isrc/include -Ithird_party/fmt/include -Ithird_party/utf8proc/include -Ithird_party/hyperloglog -Ithird_party/skiplist -Ithird_party/concurrentqueue dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_memo_merge_rollback_v1/probe.cpp -L build/reldebug/src -lduckdb -o /tmp/memo_merge_probe
LD_LIBRARY_PATH="$library_directory" /tmp/memo_merge_probe
```
