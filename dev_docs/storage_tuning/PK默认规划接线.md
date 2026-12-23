# PK默认规划接线

2026-12-15；P2/T5的下一局部切片，承接[PK等值候选](PK等值候选接线.md)。局部接线及CSE集成门已通过，不当作整体验收。

## 复用与边界

已检索PhysicalPlanGenerator::Plan/ResolveAndPlan、plan_get、NativePhysicalPlanBuilder与CBO候选提供器、NativeCostModel、get_scan_work/get_lookup_scan及原产品测试。缺口是默认RBO物理规划从不请求已有lookup候选。候选资格、冻结参数、布局事实、预算与LookupColumns供数均可直接复用；禁止在adapter或执行器重新选择访问算法。

在既有PhysicalPlanGenerator::Plan入口、列绑定解析之前遍历原逻辑树，仅对已有get_lookup_scan和get_scan_work、无子输入且有过滤的GET请求候选。先ResolveOperatorTypes，供冻结计划记录输出类型；工作事实共用同一个query-local state。两侧都有可信工作估计才使用现有NativeCostModel比较单机单线程SCAN工作量，公共输出/下游成本相同，工作比较不引入新的权重或阈值。严格更低才Bind既有冻结计划；缺估计、无候选、成本相等保留普通路径，原回调负责资格/规划预算不足回退。

NativePhysicalPlanBuilder不调用该Plan入口，而直接构造已选图；不会重选CBO的TABLE_SCAN/STAGED_TABLE_SCAN/LOOKUP_TABLE_SCAN。仅新增默认RBO的既有访问能力，不切换debug_enable_cbo默认值，不注册staged默认选择，不变更磁盘/事务/快照/RowTarget/维护/预算。PK-only、完整残余过滤、跨tablet、旧快照及失败源不可恢复继续走上一切片实现。

## 验证计划

扩展原rocks_scan_pk_lookup测试，使两类PK在RBO/CBO分别执行完整投影、COUNT、NULL、参数重绑、私有更新回滚、提交更新/删除重插及旧快照；非PK条件保留普通路径。先只改测试跑RED，再接线GREEN及原冻结/预算/源状态相邻门。实际CLI复用sql_replay，在F盘既有只读持久数据上旧/新/新/旧，命中/未命中、原生点查/非PK对照独立计时；输出与画像另核对，不以毫秒计时精度内差异宣称加速。无源码变化不机械重跑容量或600秒公平性。

公共头不变，真实构建shell/dll/扩展与测试bundle；只声明实际运行Windows产品测试，核心成本C++开关OFF、Linux未测。证据保存F:/db_test_data/storage_tuning_20261213/runs/pk_rbo_*，原始失败不覆盖。

## 剩余

P0原无trace公平性失败、宽表变更/更广容量与长稳仍开放；P1非PK条件/聚合及DML共同供数继续。缓存A/B、T4原确认和T6延期保持；IN/多键/批量JOIN及规划开销不由本切片关闭。

## 局部门证据

RED pk_rbo_red_01：默认RBO命中报告full，与新增pk_lookup期望不符；非夹具失败。green_build_01六目标实际8步/36.793秒。pk_rbo_green_01两项/11秒、0skip；pk_rbo_adjacent_01十项/10秒、0skip；两批均冻结通过，覆盖原staged计划/身份/合同、local owner、工作事实/谓词、source/ANALYZE统计与投影/完整过滤。没有修改公共头。

实际CLI pk_rbo_cli_abba_01旧/新/新/旧：旧模块为上一轮cte_boundary_merged（30b0efe代码），同一32768行已提交Pending Base数据、READ_ONLY、RBO、2预热+4正常、每组8正常样本及每进程48行完整值/类型通过。命中/未命中/Native点查/非PK对照的两侧热态中位数分别1/1/0/3ms；CLI精度1ms，0是量化值，不能当作零成本，无稳定加速或超噪声回退声明。首进程冷启动不用于热态收益。

独立pk_rbo_cli_profiles_01四项冻结通过：默认RBO旧full、新pk_lookup，CBO命中仍pk_lookup、非PK仍full。新源实际逻辑lookup请求1、Base解码页2/payload74756B；旧普通源原生过滤同样只处理1行，不能宣称少过滤32768行或零解码。候选能力填补与已有SQL语义通过，不等于全部PK性能对齐。移除PhysicalPlanGenerator::Plan中的SelectLookupScans调用即可一行回退默认接线，CBO候选保留。

原始run/模块/源码/构建日志/可复算summary归档evidence/pk_rbo_20261215a；正常A/B不因共享分支后续合并改写身份。待审查共享CSE条件位置/去重改动后真实重建，并做源定向及实际CTE/条件SQL相邻门。

## 共享CSE集成结果

正常合并1868b560b85所含2a2957cd0fe的CSE改动为c0ef70eee42，已push；保留条件位置顺序、必求值证明与双方规划入口。六目标真实9步/69.984秒重建，公共CSE头对应优化器对象实际重编；没有把别处的核心C++运行当作本机测试。pk_rbo_cse_merge_green_01四项/13秒、0skip；pk_rbo_cse_merge_cli_01既有37项实际CLI；pk_rbo_cse_nested_cli_02六项，各4097行完整值/类型，含NULL、重复外层/独立内层、两个不相交CASE、条件位置在独立位置之前，RBO/CBO两侧均通过冻结门。

nested_cli_01首版预期以空单元格代表NULL，当前CLI实际显示字面NULL，六项均由此失败；逐格确认除此之外完全相同，保留原run/spec，另存正确NULL合同spec后新run复验通过，没有修改产品。原生probe计数/核心C++开关仍OFF，此实际SQL门只证明值/类型，不证明CSE工作量收益。

最终模块/源码独立归档cse_merged，构建日志build_logs，机器检查点见[本地索引](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/storage_tuning/PK%E9%BB%98%E8%AE%A4%E8%A7%84%E5%88%92%E6%8E%A5%E7%BA%BF%E6%A3%80%E6%9F%A5%E7%82%B9.json)。前述正常ABBA仍对应pre_merge身份；不以最终链接变化重复同档性能，未新增性能结论。P0/P1/P2其余未决仍按实施方案活跃。
