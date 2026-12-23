# 换机接手记录

**当前接手入口**　先读[主跟踪文档](README.md)和[产品架构重构进度](implementation_plan.md#产品架构重构)。以下为重构前的业务验收快照，末尾候选暂缓。

2026-12-20，分支 `cbo_20261204`。从仓库根目录操作。先读根 AGENTS.md、[产品规范](../agents/AGENTS.md)、[专项持续执行规则](README.md#持续执行规则)和[最近一轮计划](implementation_plan.md#窗口计算与受控维护)。本文是迁移快照，后续以主文档和最新提交为准。

## 原业务批次接手位置

- 最近一轮从 `c54070447ce` 到 `f4d368f9b24`，P0 九项、P1 十项已验收并推送，无运行中任务。本次同步到 `b21bb0de9ba`，其间远端只改存储专项。共享分支继续向前，先执行 `git fetch origin cbo_20261204`、`git status -sb` 和 `git log --oneline HEAD..origin/cbo_20261204`。核对远端变更后同步，用 `git merge-base --is-ancestor f4d368f9b24 HEAD` 确认包含验收点。无需回退分支。
- 用户最近限定 P0、P1，暂缓 CBO，P2 未纳入。历史批次编号重复，勿重新打开已验收的 19 项。下轮收到推进指令后先按最新差距制定独立清单和量化标准，写入实施计划再执行。旧 Goal 状态和聊天记录无需作为执行依赖。
- [逐条台账](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/self_evolution/stage_account.csv)有 778 个原 SQL 编号。完整结构 773，实测 695，双轮命中 691，全成本通过 562（559 份文本），去页脚 436。[160 条历史拒绝](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/self_evolution/window_review.csv)中 27 条转正。累计值来自各次合格窗口的并集，不代表同时启用的整体提速。
- 自动维护 35 族由 [33 族编译目录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/self_evolution/automatic_windows.csv)和[两族宿主页解码](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/self_evolution/adaptive_pages.csv)组成。历史重复实验不能按 CSV 行数累加。页脚共享编译的[全准备成本](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/self_evolution/footer_preparation.csv)降幅为 44.03% 和 39.95%。常规执行接入见 `src/selfevol/runtime/scan_decode.cpp` 的 Start、QueryEnd、Transfer。显式启用，空闲连接间移交，默认关闭。np18a/b 对应定距及变距解码，np21m/d/r 对应单调切片、末端日期和可空反向分桶。

## 迁移输入

Git 不包含旧机的业务输入。另行保留同级目录 `../yihudb/data/` 下七个 Parquet 文件（共约 20 GB）和 `../yihudb/test/queries_full/` 的 778 份原 SQL。保留文件名、字节和换行。下列数据摘要来自旧机 np21r.freeze，SQL 摘要取交接时目录。缺输入时只能复核已有记录。部分业务测试缺环境变量会直接返回，须检查实际工作量。

```bash
set -euo pipefail
export YIHUDB_COVERAGE_ROOT="$(cd ../yihudb && pwd)"
(cd "$YIHUDB_COVERAGE_ROOT/test/queries_full"
 test "$(find . -maxdepth 1 -name 'Q*.sql' | wc -l)" -eq 778
 test "$(sha256sum Q*.sql | LC_ALL=C sort -k2 | sha256sum | cut -d' ' -f1)" = f04760f82ef47d096816061209e2ef5381970fe2e441b243cb9feb42416fe750)
sha256sum -c <<'DATA'
10674ecb77472aae3b06264609cbf78134dbba714adf9718b3c41ad32289ec95  ../yihudb/data/city.parquet
a11b99012dd21d7ae9a44fe1a3f374a33f73a3b958c854b42a448470e459ff70  ../yihudb/data/clicks.parquet
7ee5f5e6d5dd131c6ac4800d4359376a9929e50d2a26e9326a1c9d96780bc353  ../yihudb/data/cust.parquet
e1dc39cd38809587ad966d1929d15d0f158e2d727a902e462d84828e9db303dd  ../yihudb/data/inv.parquet
9492a444f981096c932be848d489d563a41acfb7f59ea960eccd282e0522e17b  ../yihudb/data/orders.parquet
90f644fe951d955d8ef72d34b4d664b5f711cbf7fd0f77e6576fb1fead01cb35  ../yihudb/data/prod.parquet
bf0a0d928fc8cef6434d4d521797232225820771ddc97b7c6667dd7d69274b8e  ../yihudb/data/returns.parquet
DATA
```

旧机 `build/np*`、`build/no*.sh`、原始日志和工具目录未入库。若要回查旧机逐对耗时，单独留存对应 .freeze、.log、.rss 和构建配置。新机从源码重建，避免复用含绝对路径的 CMake 缓存。旧机两个无关的 new_optimizer 未跟踪程序无需迁移。

## 先复算，再按需构建

以下 Bash 在临时副本中复算历史台账，不运行 778 条业务查询。保留 nn1d 这个历史回测分界。若结果与 Git 不同，先查输入版本、统计脚本和提交差异。

```bash
set -euo pipefail
d=dev_docs/self_evolution
tmp=$(mktemp -d)
cp "$d"/*.csv "$tmp/"
python3 -B test/selfevol/stage_audit.py "$tmp" ../yihudb/test/queries_full
python3 -B test/selfevol/summarize_inventory.py --review-windows "$tmp"/{benefit_admission,reuse_baseline,replay_hotspots,reuse_backtest,page_backtest}.csv nn1d
for f in stage_account query_status replay_hotspots page_backtest; do
  cmp "$d/$f.csv" "$tmp/$f.csv"
done
```

Linux x86-64 参考配置为 GCC、CMake、Ninja 和 LLVM 19 开发包。先确认 `llvm-config-19` 与共享库位置。旧机另配 SELFEVOL_WORKER_LIBRARIES 链接同版 LLVM 静态组件，生成 selfevol_component_compiler。下面使用 [CMake 支持的共享库分支](../../test/selfevol/CMakeLists.txt)，生成 selfevol_compiler。两种工作进程的 RSS、启动和编译成本要分别校准。若需复现静态配置，按新机 LLVM 库目录和系统依赖设置该变量。确认测试包实际启用 SELFEVOL_JITLINK_BUDGET。

```bash
set -euo pipefail
b=build/selfevol-release
lib="$(llvm-config-19 --libdir)/libLLVM-19.so"
test -f "$lib"
cmake -S . -B "$b" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_UNITTESTS=ON -DBUILD_EXTENSIONS='json;parquet' \
  -DBUILD_YIHUDB_PROGRAMS=OFF -DBUILD_YIHUDB_ROCKS_STORAGE=OFF \
  -DENABLE_SANITIZER=OFF -DENABLE_UBSAN=OFF \
  -DSELFEVOL_LLVM_INCLUDE_DIR="$(llvm-config-19 --includedir)" \
  -DSELFEVOL_LLVM_LIBRARY="$lib"
cmake --build "$b" --target duckdb yihudb_selfevol_tests_loadable_extension test_loadable_extension -j2
grep -q SELFEVOL_JITLINK_BUDGET "$b/build.ninja"
```

先用合成差分检查安装。仅加载自己构建的本地测试包。

```bash
set -euo pipefail
b=build/selfevol-release
"$b/duckdb" -unsigned -batch -bail -csv -c "LOAD '$b/extension/test/test.duckdb_extension';
SELECT * FROM run_tests(['cpp:yihudb_selfevol_tests:Self evolution ordered slice strategies'],
test_roots=['test'],extension_roots=['$b/test/extension']);"
```

业务复测沿用上面入口，设置 YIHUDB_COVERAGE_ROOT，按需将测试名换为 `Self evolution YihuDB automatic monotone slice`（Q351 训练，Q361、Q372 留出）。冻结源码、二进制、数据和按训练、留出顺序排列的三份 SQL 摘要。两个独立进程串行运行，首轮 unset YIHUDB_REVERSE，反序轮设为 1。保留同前缀的 .freeze、0.log、1.log 和各进程 RSS、CPU。用 `python3 -B test/selfevol/summarize_inventory.py --automatic-windows 输出.csv 前缀` 核验。新机单独建立原生对照，禁止拼接两机窗口或并行构建。复测旧编号不新增累计值。

## 历史业务候选，重构期间暂缓

1. **P0 业务收益。** 从 [核账表](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/self_evolution/stage_account.csv) 的 129 条 cost 按原生耗时、两轮毛省、独担费用和同形复用量筛选。Q673 每轮四对毛省约 0.47 秒，但完整观察与校验约 4.1 秒，优先研究降低准备成本。Q558、Q696 条件投影双负，需改变执行算法后再测。Q409、Q687 预测误发布，实际仍拒绝。保留原对照和历史失败窗。
2. **P0 覆盖差距。** 4 条 missing_hit 为 Q407、Q479、Q480、Q523。先核查过滤后是否有真实输入。另有 78 条 no_input、5 条 no_entry（Q35、Q56、Q254、Q363、Q389）。不要以命中空计划、改写原 SQL 或移除分母提高覆盖率。
3. **P1 自动维护。** 优先验证页解码在分布与选择率切换下的复查采样和退役，跟踪跨连接版本隔离、编译预算及冷路径开销。新增族坚持一训两异文留出、同版跨连接、完整结果一致、每轮每条至少两对、净省超过对照、退役释放。可参考 [业务维护测试](../../test/selfevol/observed_maintenance.cpp) 和 [解码测试](../../test/selfevol/checked_cast.cpp)。
