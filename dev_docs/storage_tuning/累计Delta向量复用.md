# 累计 Delta 覆盖更新向量复用

2026-12-16，P0/P1 进行中；向量移动原型未接受，生产保留原合并路径，仅落地散写计数与既有探针扩展。继承[累计Delta写入工作量](累计Delta写入工作量.md)的全部格式、原子提交、版本与普通 Native 128MiB/原膨胀公式合同。

检索 StageGroupData、DecodeColumnPage、ScatterStorageColumn 和现有 wide_delta_write_probe_smoke：旧累计 Delta 完整解码后，总会再向新向量散写全部旧值。若本次位置均已存在，位置集合不变，原解码向量可直接作为合并接收器；新增位置仍走原扩展/散写路径。复用原 Vector 移动所有权，不新增缓存或编码格式。完整校验、输入覆盖、重新编码及逐字节相等省 PUT 保持，scratch 上界不降低。

先记录实际旧值/输入散写数量，并以已有三列 NULL/空串/长串/负零测试要求覆盖更新旧值散写为零，形成 RED；再修改接收器。沿现有宽表探针增加两项 CSV 计数，验证新增位置回退与覆盖更新，复用其同步写、全值/类型、旧快照、rewrite 和 reopen 校验。公共指标头改动须真实重建六目标；独占构建和测量，不并行运行其他测试。

产物根：F:/db_test_data/storage_tuning_20261213/evidence/delta_vector_reuse_20261216a。当前尚未验收；不宣称墙钟改善或整体对齐。只执行受影响定向与原受控小档，不重跑容量、600秒、公平性或全领域测试。

## 当前验证

red_build_01 六目标真实69步/154.212秒完成；公共 StorageWriteMetrics 依赖的生产模块及所有 Rocks 测试对象重建。第一次 red_01 在链接完成前错误启动，使用旧测试模块，已标 INVALID，不计证据；完成后 red_02 冻结通过检查并在新增断言 9==0 处准确失败。

原实现 control_a1 小档完整通过（1项27秒）：同值128行的旧值散写7164、输入2304；新位置128行同为7164/2304，新位置1行为7164/18，单列新位置128行为398/128。Prepare 的 mutation/serialized_bytes 仍分别为59/7136107、59/5356628、8/3063503、41/10029，不改变拒绝合同。

修改仅将完整解码的私有 Vector 在位置并集基数不增加时移动到 merged；基数增加仍原路径。green_build_01 六目标真实6步/25.104秒；green_01 为15项28秒、0skip、输入/模块冻结通过，覆盖原累计Delta/绝对ordinal、private及NULL、读资源、Prepare失败、宽值预算与staged SQL。受控宽表同夹具ABBA进行中，原生oracle、全值类型/旧快照/rewrite/reopen及读取控制均保留；尚未据计数或单轮时间宣称加速。

## 性能门与处置

同机同夹具 control_a1 → candidate_b1 → candidate_b2 → control_a2 均通过全12阶段、24条件聚合、同步提交、旧快照/rewrite/reopen 和冻结；每进程每查询2预热/4正常。两侧8个正常样本中位（微秒）：同值提交46077.5/56126；等长改单行142153/131845.5；PK读56202/63537.5；非PK条件聚合5841/10720.5。候选旧值散写7164→0，输入2304及全部Prepare mutation/bytes/准入结果与control逐项一致；新位置回退三档旧值散写7164/7164/398保持。

候选B2全进程WS峰321437696B低于A1的350429184B；这些含准备/oracle，不能分配为合并步骤成本。B2读取控制和同值提交一起变慢，不能凭墙钟猜测锁、I/O或原型本身，也不能用计数下降覆盖墙钟反证。当前没有充分证据排除可归因回退，向量移动未达到接受门，已从生产及新增断言撤下；完整candidate.patch、源/六模块镜像、RED/GREEN及四批原始证据保留F盘。

当前交付只有两个每批散写计数和既有宽表Prepare CSV的两列，无每行计时/新缓存/新格式或行为变化。方向继续活跃：下一步复用既有ThreadCPUTimeNs/ProcessCPUTime及Prepare-ROLLBACK探针，独立定位Decode/旧值复制/Encode/Native准备的CPU及峰值，避免把sync/LSM等待当作复制成本。先确认其绝对成本与收益上限，再决定替代接收器；不重复相同ABBA求绿，不关闭累计Delta新位置写放大或既有P0/P1/P2待办。

集成前先审查远端3260a831e52的代表投影统计复用（无外部scope、canonical child身份/当前布局验证，保持保守回退）。正常合并后只补受影响存储与实际CBO SQL定向，原型四轮保持独立镜像身份，不重跑长窗/容量。

## 当前交付集成验证

计数与证据提交658bfe0d35b，正常合并远端为56b8092096f；六目标15步/77.041秒真实重编重链，未在链接完成前启动本轮验证。integrated_green_01 为12项21秒/0skip/冻结通过，含原累计Delta/NULL/Prepare失败及两PK类型、旧快照/保留输出、三source竞争和staged SQL；integrated_cli_01 原37项实际SQL（CTE计算/多消费者/NULL、RBO/CBO及统计关闭）全部通过并冻结。本机core C++仍OFF、Linux未运行，不引用远端统计单元为本机通过。

最终source/六模块/cache、统计源及三批构建日志分别归档integrated与build_logs。该生产版本保留原旧值散写路径；prototype的15项GREEN及四轮ABBA仅用于原型评价，未冒充最终优化验收。无需因集成无关统计改动重跑旧容量/长窗或重复本原型计时。

再次push因远端前进被拒，审查7e7efffeded与原压缩/分区资格条件一致后正常合并为3339bee6a29：只将无group、保序、grouping sets/functions等既有不适用条件前置root predicate，避免无效匹配。六目标8步55.329秒、3项12秒定向及37项实际CLI全部冻结通过；本机core C++仍OFF。源/模块另存aggregate_root_integrated，原型计时不变，不重复容量/长窗。

第二次push遇远端a42968ea6e7，审查AggregateFilterExtractor与原FilterPushdown职责后正常合并f1a2fd32d0f：无有效聚合FILTER的惰性region免建片段，原输入/不透明孩子谓词保持。六目标8步53.395秒、3项12秒/0skip及6项RBO/CBO实际SQL（全部FILTER、混合FILTER、输入WHERE+GROUP+HAVING）冻结通过；模块/源另存filter_integrated。本机core C++仍OFF，未重跑原型或容量。
