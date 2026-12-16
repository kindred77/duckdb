# 多对父组的同余归并

A 为 d3291c133b8，B 为本目录同次提交的 Memo。Linux reldebug，单进程、两核亲和性，
连续记录 CPU 温度。以同一探针依次加载 A、B、B、A 的动态库，分别保留标准输出。
两版 Memo 头文件一致。从仓库根目录在已有温控环境内串行执行，按轮次选择库目录。

```bash
c++ -O1 -g0 -DNDEBUG -std=c++17 -Isrc/include -Ithird_party/fmt/include -Ithird_party/utf8proc/include -Ithird_party/hyperloglog -Ithird_party/skiplist -Ithird_party/concurrentqueue dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_memo_congruence_v1/probe.cpp -L build/reldebug/src -lduckdb -o /tmp/memo_congruence_probe
LD_LIBRARY_PATH="$library_directory" /tmp/memo_congruence_probe
```

每个样本新建两个等价输入，依次登记每层 N 对投影。各对读取左右孩子中同一槽位。
sparse=1 时额外登记 3 × N × 层数个无关投影。只计一次 MergeGroups。
合并后要求每对父组代表相同、仅余一个活动逻辑成员，重插全部左侧投影命中原代表且版本不变。

每轮 repeat=0 开启 MemoProfile，仅统计 HashGroupExpression 次数。其余八条关闭统计，
hashes 列为零。每侧两轮的计数必须相同，时间取两轮共 16 个样本的中位数，单位纳秒。

| 路径 | 层 | N | A 哈希 | B 哈希 | A 时间 | B 时间 |
|---|---:|---:|---:|---:|---:|---:|
| 密集 | 1 | 8 | 60 | 16 | 265699.0 | 89817.0 |
| 密集 | 1 | 32 | 624 | 64 | 1838189.5 | 366105.5 |
| 密集 | 1 | 128 | 8640 | 256 | 4268928.0 | 1452728.5 |
| 密集 | 2 | 8 | 184 | 32 | 360646.0 | 211841.5 |
| 密集 | 2 | 32 | 2272 | 128 | 2300518.5 | 846496.0 |
| 密集 | 2 | 128 | 33664 | 512 | 24897190.5 | 3306075.5 |
| 稀疏 | 1 | 8 | 116 | 16 | 141213.5 | 95746.5 |
| 稀疏 | 1 | 32 | 1616 | 64 | 1020750.0 | 382656.0 |
| 稀疏 | 1 | 128 | 24896 | 256 | 11480020.0 | 1475434.0 |
| 稀疏 | 2 | 8 | 424 | 56 | 613896.0 | 262284.5 |
| 稀疏 | 2 | 32 | 6304 | 224 | 7409586.5 | 1056403.0 |
| 稀疏 | 2 | 128 | 98944 | 896 | 110076282.0 | 4171134.0 |

该输入按层登记，密集路径每个受影响表达式计算一次哈希。稀疏双层首轮预计算 4N 项，
底层归并后在上层第一项前重新计算剩余 3N 项。此前处理过的父组受影响时仍需提前重算。
时间受频率与系统负载影响，只描述此探针。没有测量乱序依赖、递归环或端到端查询收益。
