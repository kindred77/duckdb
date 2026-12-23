# 累计Delta写入工作量

2026-12-16；P0容量归因/P1写路径执行中，承接[宽表版本变更](宽表版本变更容量.md)。目标仍是产品关键路径对齐，不能把Native128MiB拒绝改成通过来清单收口。

已重读迁移主计划确认：普通记录原准入算法及write_headroom_bytes=128MiB保持；按需载荷扩展专指新增Base载荷，维护1GiB也仅限真实maintenance。不得把普通Delta伪装为Base或维护，不能拆成多次提交、自动重试、提高默认预算或更改累计Delta格式。

复用原wide mutations 8192行小档、PreparedCommit::Metrics/NativeResources::EstimateWrite及F盘runner。新增隐藏probe别名，仍执行原完整小档，但在三批dense已ACK/第四批明确REJECTED后，分别为128行全列新值、1行全列新值、128行单列及128行已相同值准备事务，记录原mutation_count/serialized_bytes/native_buffer_capacity/reserved_bytes及原公式是否可准入，随后销毁prepared并显式ROLLBACK。不额外持久提交或重试，不把prepare预留当真实RSS/Native驻留或WAL字节。

每个probe使用原SQL UPDATE、原事务Storage.PrepareCommit；无Base插入/维护，payload_bytes为0，预算与计算入口和实际普通commit一致。表ID/rowgroup/列/范围、快照和完整数据核验沿用原小档；原生oracle只同步已成功的正常语句，probe后四阶段数据应完全不变。该取证不重复139264行/600秒/大矩阵，先真实test bundle构建再唯一probe小档。

代码/候选检索范围：native_resources.cpp的EstimateWrite、prepared_batch.hpp/PreparedCommitMetrics、StageGroupData累计Delta合并、delta_store.cpp原未压缩列页、既有SQL fixture及run_storage_check。先量化实际准备批和重复工作，再决定可在原合同内落地的切片；需改变格式/准入语义时先提出具体方案供确认。P0原公平性/长稳、P1非PK/DML、P2批量JOIN及已登记缓存/T4/T6边界不变。

## 原准备批实测

probe_01小档1项19秒/0skip/冻结、完整原数据及回滚后所有阶段通过。四种准备批依次为：新128行59条Native mutation/7136107B、单行59条/5356628B、128行单列8条/3063503B、128行相同值59条/5352170B；native buffer容量分别10359572/7669832/4595087/7669400B，prepared总预留不是RSS。原公式分别判定拒绝/可准入/可准入/可准入；第一项估算156150960B，确实超过134217728B，不把真实公式合同拒绝诊断为临时WBM满。

已证明重复赋值仍重写整块累计Delta，给出原合同内的通用优化：沿原DecodeDeltaRecord、旧位置/值合并及EncodeDeltaRecord完整校验/编码后，只有新旧完整记录（含键域匹配的header/位置/类型/值）逐字节相同时，保留原记录，不再复制到pending.deltas或Native WriteBatch。原已持finished/pending记录不删除；新位置或值变化仍原样写入。不是SQL数值相等判断，不能将NaN/正负零/NULL/空或不同字节字符串混同。

DirtySynopsis、pending.row_groups/tables及TouchTablet照常执行，SQL affected rows/表写版本/冲突fence/提交收据、sync ACK/UNKNOWN均不改。事务仍是写事务，不变成只读，不跳过提交；既有索引/bitmap及资源准入不改。此切片不减少首次新Delta、改变字节的更新或新128行的实际准备批，不关闭前述新值写入上限。

新增原产品测试rocks_delta_identical：三个类型列的同值/单列改变准备批必须恰少一个Delta mutation；实际同值提交仍推进表版本并拒绝并发旧写者，完整Unicode/NUL/NULL/空串/负零、旧快照及私有连续更新后回滚核验。red_01实际14==15暴露未省Delta，非夹具失败。先六目标真实重建、该门及原Delta/Native事务/pending私有相邻，再原probe与实际旧/新写入对照；不重跑139264行/600秒。

## 局部门与对照合同

green_01：11项13秒、0skip/冻结，通过精确Native mutation差、实际同值提交的写版本/并发拒绝、Unicode/NUL/NULL/空/负零及私有/旧快照；原Delta/Native事务/pending相邻也通过。probe_02原完整小档19秒通过，新128/单行/单列准备批字节和mutation数逐项不变，同值128的59条5352170B变为41条10029B，buffer11336B、prepared总预留11944B。只省18次完整Delta PUT及相应Native批/WAL工作，仍执行原全校验、合并、编码与字节比较，不宣称这些CPU工作消失。

第一次实际CLI旧/新/新/旧（actual_abba_01）在生产默认后台开启的独立可写副本发生table write version changed：四个进程均非零退出，原FAIL/时长保留，不用于成功请求的速度倍率或性能验收，也不重试/放宽fence。未做逐线程归因，不将所有长请求或拒绝独占归因某一个维护阶段。原139264行失败数据始终是冻结种子，未修改；Native oracle另以READ_ONLY输出控制及校验值。

受控实际提交对照改用同一个现有wide fixture/native resource owner，原后台Base关闭、Rocks LSM正常的合同不变。仅probe模式增加2预热+4正常的四条实际SQL：128行同值全列UPDATE、1行单列等长且尾字节改变UPDATE、PK读取与非PK条件/聚合。每个UPDATE都正常sync提交并校验affected rows，不是prepare-only；Native oracle只在计时外同步有值改变的更新，六轮后仍进行原12阶段全值/类型及24项条件聚合/旧快照/rewrite/重开。计时使用steady_clock微秒，结果收集和oracle比较在窗口外，不在窗口开启Profiler/CPU采集。

为复用原runner而非新造框架，新增可选DUCKDB_STORAGE_TUNING_IMAGE根；未设置时沿原build路径，不覆盖原DUCKDB_TEST_BUILD_DIRECTORY环境，设置时复用已有TestBuildDirectory override加载该镜像的所有匹配模块。exe/dll/扩展/bundle/cache及实际编译的源文件/身份独立归档control_image与candidate_image，两个镜像benchmark测试体逐字节相同；只差生产storage_data.cpp的记录字节相等分支。当前工作树只作冻结审计，实际链接源身份以各镜像source_identity/source快照为准。恢复候选后的六目标真实构建，不把最后工作树混成旧镜像。

control_build_01因误用旧MaterializedQueryResult类型失败，改为本仓库QueryResult，control_build_02通过；原日志保留。两侧均在F盘运行，独占build/data，旧/新/新/旧各一次小档；每组共8正常样本。只补这一受控对照，不重复默认后台失败或139264行/600秒。该对照不关闭默认后台公平性/维护竞争，也不覆盖新的128行数据改变的原容量拒绝。

## 最终局部门

审查将非pin旧值复制缓冲的Reservation移到PinnableSlice外层，覆盖新增字节比较，并按析构顺序先释放实际缓冲再归还额度；private/pin路径仍原0附加额度。owner_build真实六目标通过，owner_green_01为13项25秒/0skip/冻结，新增低预算/源owner相邻。早期candidate_b1仅原型，单列保留，不混入最终样本。

最终受控顺序为control_a1、final_b1、final_b2、control_a2，四批均完成原12阶段全值/类型、24项条件聚合、全部实际sync更新、旧快照/rewrite/重开及完整CSV/冻结。A1镜像未变，中间插入的原型及owner重建不计样本，预热仍各2轮；只有同一final_image的两B批参与统计。8个正常样本/侧/查询的中位数（ms）：同值128行208.160→58.859；等长改1行246.995→147.365；PK读87.355→47.960；非PK条件聚合5.813→4.818。不同等待/LSM状态会影响混合窗口，不将所有差额归到某一函数，不作为默认后台/冷态/尾SLA或整体对齐声明。

读控制B2单批中位7.676ms高于两A批约5.8ms，保留该差异。因没有直接读取代码变化，另用原8192行、三批dense后/删除前的持久Delta现场做READ_ONLY隔离：read_control_01四进程各2预热+8正常、结果与native oracle一致/冻结，单进程正常中位old5/4ms、new8/4ms（CLI精度1ms）。同一最终镜像两进程有不同档位，不能独占归因代码或虚称零波动；不以反复采样求绿覆盖它。受控NoOp中位改善及精确Native工作下降为本切片证据，读取控制/默认维护竞争仍独立跟踪。

F:/db_test_data/storage_tuning_20261213/evidence/delta_write_work_20261216a保存baseline/control/candidate/final镜像、真实编译源/source_identity、原始失败/样本/summary/脚本与七次构建日志；[机器检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/storage_tuning/%E7%B4%AF%E8%AE%A1Delta%E5%86%99%E5%85%A5%E5%B7%A5%E4%BD%9C%E9%87%8F%E6%A3%80%E6%9F%A5%E7%82%B9.json)。普通128MiB/16倍公式和格式均未变，新128行7136107B仍拒绝；回退为移除逐字节相等的continue分支并把encoded Reservation作用域恢复到原解码块，无格式迁移。

推送前共享分支新增PK输出独立于可复用VectorCache的持有/三source竞争重放测试，以及CTE超大等长字符串每行独立heap定价、Memo cutoff/merge测试。已逐项审查，准备正常合并，公共CostCTEStorageBlock头必须真实重建；本机核心C++仍OFF，不能把远端Linux核验当本机。仅补本NoOp与PK/冻结/三source门及实际CTE/超block字符串SQL，不重跑本ABBA/容量/600秒，集成模块另存。

## 共享集成完成

独立实现72c7c2ef9c0，正常合并ab1a41ab991及之前共享改动为f3132921cc9。六目标18步/81.187秒真实重编重链，公共CostCTEStorageBlock布局的CBO/执行/主模块和实际扩展/bundle闭包覆盖。merge_green_01六项15秒/0skip/冻结（含NoOp及新增三source竞争、pruning一致/固定图重放、PK长值在output.Reset后保留、源owner）；merge_cli_01既有37项及oversized_cte_01两项均通过。后两项为RBO/CBO、四行两列300000/524289字符（均超普通block）及固定列交错的MATERIALIZED CTE，验证完整长度、数值、前后缀和类型，不当作核心成本数值单元；本机该开关仍OFF，Linux未运行。

集成模块/源/cache另存integrated；原受控四轮仍绑定control_image/final_image，未因共享代码集成冒充最终链接速度或机械重复容量/长窗。42个旧模式归一化/原环境实算保留，默认probe为空，未设image时不覆盖用户已有build-directory环境。新128行容量拒绝、默认后台表版本拒绝及读控制进程档位波动仍开放，整体P0/P1/P2未完成。
