# Lookup单页输出复用

2026-12-16，P1/P2进行中。沿[常量多键候选](常量多键PK候选.md)评估受控组批时，确认LookupColumnsData已完整生成每个原PK页的独立结果，却无条件再次分配最终DataChunk并逐列Scatter。先去掉已证重复搬运，继续保留真正批取前缀/组批事项；不把本项冒充NativeMultiGet摊销完成。

检索ReadData的选择/可见性/最终staging.Move与独立复制、DataChunk::Move、原Lookup页分组和output_positions、ColumnLookupResult的metadata预算及已有私有/多页/旧快照/宽值测试。复用原已生成DataChunk的所有权转交，不新增缓存、读取API、格式或资源域，不改变Base缓存A/B读取语义。

资格为仅一个结果页、完整输出行数/列数、每列类型匹配且flat、原output_positions严格为source=i/target=i。全部原Native/bitmap/值/类型验证、page/Delta工作区及最终retained/gather原预算检查先完成，再Move；其他情况保留原分配/Scatter，包括多页乱序聚合和空结果。请求仍原128MiB及原保守计价，不借Move降低预算公式，不保留新的文件句柄或快照缓存。

追加保留空间门：单页和identity映射本身不保证紧凑。新增私有/已提交Delta覆盖测试，262144B原Base字符串改为small，未加门的Move实际仍保留262169B，retention_red_01为4通过/1失败且冻结一致。候选只允许原生STANDARD/STRING buffer，附属holder必须报告非零实际allocation（不报告的间接引用保守回退），整批GetAllocationSize合计不得超过原output_header+4×output_payload；未满足仍走原最终gather并释放旧堆。沿用原输出预算，不新增产品阈值、不将预留额度声称为RSS。测试要求小值输出实际allocation小于65536B、fallback复制两列、旧快照仍返回完整大值；并覆盖private及committed两状态。

复用StorageReadMetrics增加lookup_values_copied，只计最终gather的实际单元数，原生SQL累计导出到rocks_scan.lookup.values_copied；不把它写成所有读取/解码零复制。每结果多8B计数位于原控制额度内，无逐行时钟。原多页/多RG夹具要求仍复制完整结果，原私有owner夹具扩展NUL+8192字节字符串、全部四类型/乱序投影、重复/miss及已发布压缩Base两状态，要求最终复制0；生命周期和额度释放保持。先在旧gather下验证工作量RED，再Move与定向/相邻门；这是优化工作量断言，不称生产语义缺陷。

真实公共头六目标依赖闭包重建，冻结后独占运行；正常对照复用原operations_only的474记录/14组（PK单键与同页128键、SQL命中/miss/JOIN及写入），不跑完整读五状态、容量或P0长窗。所有源/模块/原始产物在F:/db_test_data/storage_tuning_20261213/evidence/lookup_page_transfer_20261216a及独立runs。接受还需检查实际工作减少、owner/预算及受影响/对照无可归因超噪声回退，不以计数单独替代验收。缓存A/B仍待明确回复，P0公平性/更广容量、非主键表条件聚合、T4/T6及其余P2保持。

正常ABBA四轮各474条/14组，调度及语义状态一致（Native cache/memtable实际占用另记，不要求运行时占用逐字相同）。API单键中位114/112/112/114us，同页128键333/326/329/359.5us；SQL命中A均值5927.5/B6297us、未命中5504.25/5795.5us，原生两项亦有B1波动，不能省略该反向结果或报SQL加速。64行同步INSERT控制约+6.71%，但该路径没有修改，四轮IQR与HDD尾延迟单列；采样WS433.92/433.23/434.79/433.96MiB，不据采样声称精确峰值或内存节省。下一仅复用常量多键现成32768行静态READ_ONLY数据、既有SQL replay driver与RBO三查询（多键/单键/非PK控制）做ABBA，隔离每轮写入后状态与公共规划波动；不重跑474条求绿。它不替代外置Base大档或解释全部原波动；若出现持续候选关联回退，先诊断不落地。

静态四轮均完整值/冻结通过：Rocks三查询中位依次2/1/4、2/1/4、2/2/5、2/1/4ms，Native均1/1/2ms。B2包括非PK控制共同慢化，毫秒精度仍不足以归因；不拿本轮替换正常反向样本。下一复用既有operations_only可选pk_profile，只做A/B各一次独立诊断，读取真实算子/供数阶段及复制计数，判断正常SQL命中/未命中的差额在共同规划还是供数；带Profiler时间只作归因，不当正常速度成绩，不重跑原五状态/容量/长窗。

## 当前验收

retention_green_build_01六目标真实重建24.835秒；retention_green_01为13通过/25秒、0skip、冻结一致，包含65536原页/4098 probe、乱序重复/miss、字符串边界、bitmap、取消、预检、RBO/CBO及双tablet冻结候选/保留输出。两轮有效RED分别证明旧gather存在8次重复复制、未受限Move保留262169B死字符串；当前同页owner两状态最终复制0，大串覆盖两状态回退复制2列且实际输出小于65536B，原快照大值不变。

独立profile_a/b均通过且冻结一致，真实SQL命中输出1行、1个Base范围/2页/12996B载荷及Delta工作一致，B的values_copied=0。命中source约915.3/927.1us（仅一次诊断，不声称改善），未命中source747.4/724.2us；本次诊断run正常查询中位命中5933/5904.5us、未命中5552.5/5482.5us。原正常ABBA约0.3ms反向差没有在此持续出现，供数诊断亦不足以支持同量级回退；不据残差声称已定位具体规划函数。JOIN原仍全表供数，本次未改其资格。

接受范围是删除已证明重复的最终搬运、完整owner/预算及相邻正确性，API两次B均未慢化；保留正常SQL/同步INSERT反向样本、静态B2共同慢化和所有诊断，不报告稳定SQL加速、RSS节省或整体对齐。原4×474正常窗口与静态窗口不得被后续诊断替换。generic driver只扩展可选冻结image路径/子模块定位/输入哈希，未指定image时原命令及模式/环境保持，差异存driver_image_support.diff。最终源、六模块、源码身份及candidate.patch在candidate_image及同级产物；core C++ OFF、Linux未运行。下一继续真正受控组批、CBO/批量JOIN和动态过滤，以及原P0公平性/容量、P1 DML/非主键表条件聚合；无新设计/默认/资源权威变更。

## 共享主线集成

独立提交4b57e83e8e7后审查并正常合入远端08485c7458a/a4b4936f4b1（c3685f24034含文档）为83a99af9b18：同canonical子输入的一元统计与改写scan各自population快照复用，仍做映射/输入证明，不共用不同scan变体统计。六目标八步真实构建54.495秒；statistics_merged_01九项/19秒、0skip及statistics_cli_01二十四项实际RBO/CBO SQL均冻结通过。集成源/六模块单列integrated_image，原性能仍绑定before_image/candidate_image，未重贴计时或重复容量/长窗。
