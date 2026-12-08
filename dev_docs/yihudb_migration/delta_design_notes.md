# Base已定后的Delta承载讨论

日期：2026-12-08。状态：用户已决定Base放独立不可变列式文件、Delta只存RocksDB且提交关键本地状态共原子域；不设封存Delta文件层。实例覆盖范围等见[决策清单](decisions_and_open_items.md)，未开始实现。下文旧建议保留为被替代的讨论，不作为实施要求。

## 最新讨论：Delta仅RocksDB，直接合并进Base

用户提出专用RocksDB实例承载全部Delta，靠及时compaction控制规模，质疑封存Delta文件的必要性。当前推荐调整为：首版不设独立不可变Delta文件层，Delta只存RocksDB，逻辑合并直接生成新Base文件并发布manifest。以下原热层/封存双载体建议仅作历史备选，不作为实施要求；不为未来可能性预建另一套Delta文件reader/writer。

该简化成立的必要条件：有明确、可观测和可执行的Delta债务上限、合并吞吐与前后台资源份额、过载背压和长快照保留策略。不能仅承诺“后台及时做”，若持续更新产生的实际维护工作超过可用合并能力，队列会累积，必须限速/背压或调整布局及资源。

区分RocksDB物理LSM compaction和引擎逻辑Base+Delta compaction：前者不理解外部Base/rowgroup，不能自动把Delta折入Base。读取退化也不只由总字节决定，应观察rowgroup/列更新密度、可见版本/LSM读放大、扫描合并CPU、缓存命中、delete和长快照历史保留；不宣称体积增长必然立即或指数退化。

合并触发按实际受影响列/范围及预计重写成本定价，避免每小更新重写大segment。可按列段重写但须先确认文件manifest支持列级替换；既有旧存储PrepareCompaction能只fold受影响列，重做外部文件后需迁移这一通用能力。目标为有界债务而非每次更新后Delta清零。

独立Delta DB提供调参/缓存/后台任务隔离，但共享SSD/CPU仍会竞争。若其只能放payload，主键/可见版本/manifest都在另一元数据DB，事务仍跨两个原子域；不能把跨DB Put/Delete当成同一WriteBatch。建议先让热Delta和提交必需的本地索引/可见性状态处在同一原子域，或明确设计另一套版本化发布/恢复合同。FE全局schema与本地物理提交状态不应混为一谈，最终DB职责尚须随修订设计明确。

Base合并顺序：固定输入快照与覆盖修改集合→在提交门外生成并持久化新Base→校验布局/并发变更并发布新manifest与已吸收Delta水位→新读者跳过已吸收修改→到快照/恢复安全水位后才回收旧Base和Delta版本。并发新更新必须保留，不能按整个rowgroup直接删除全部Delta。发布与回收仍要做crash/UNKNOWN验收。

## 现有实现与不可照搬的边界

旧storage/src/column_delta.cpp中SetCell会Load并MaterializeCells；AppendTo遍历整个dirty块的位置和值、重新编码后Put回Delta CF。数据以(group,column,chunk)定位；读端按列准备overlay、positions和列向量后合并。已有列式稀疏表达、解码复用、缺失缓存和预算owner可复用，但小更新导致整块重编码/回写的风险应改造；目前是源码成本分析，不冒充新平台性能实测。

旧Rocks snapshot曾隐式保留这些块的旧版本。改到外部文件或清除热层后，不能只保留最新值并假定MVCC仍在；必须显式定义版本、封存覆盖范围和旧快照引用。

## 选择与建议

| 方案 | 优点 | 代价 |
| --- | --- | --- |
| Delta长期全部RocksDB | 小随机写、WAL和KV定位成熟，首期实现直接 | 大量Delta累积后，列扫要经过LSM/版本合并；保持整块覆盖会放大更新，不能让热层无限长大 |
| Delta全部内存加WAL并刷文件 | 更直接控制批量列式布局 | 自行实现日志恢复/刷盘边界/索引和背压，迁移规模大；每小事务刷文件会碎片化 |
| 热RocksDB + 封存列式Delta文件（推荐） | 热更新与列式扫描分工，可复用原有Rocks写路径和列式overlay | 两种读取载体、版本化封存切换/快照/GC必须统一，不能重复计费或重复应用 |

事务未提交写集是私有状态，不与已提交热Delta混淆。推荐生命周期：DataChunk→有界事务私有列批→提交后的热Delta→不可变Delta segment→Delta小合并或Base重写。新插入行须具有完整行内容，封存可直接形成新Base rowset；不要求先当作旧Base上的稀疏patch。更新存被改列，DELETE存带版本的tombstone；NULL和未改列严格区分。

## 热层职责

承接高频PK upsert/update/delete及部分列更新；使用批量事务记录/小增量块，避免每次修改读改写整个累积Delta块。最终key粒度按稀疏/密集更新和读放大取证，不把一cell一KV或一事务一文件固定为通用答案。表达式计算由DuckDB完成，不在热层实现另一套执行器。

热Delta需携带table/tablet、行身份或绑定的rowset/layout epoch、column、commit version及操作顺序/行生命周期。PK删除再插入不能复活旧patch；Base重写若改变行位置，须重定位/版本映射或提交校验拒绝旧布局写入，不能永久复用裸row ordinal。

建议本机热Delta与其提交必须同步变更的主键索引、可见版本、manifest更新放在同一本地原子域，可同RocksDB不同CF。职责分层不强制每类状态独立DB；若物理拆成多个DB，须先补版本化提交与UNKNOWN恢复协议，不能沿用单WriteBatch原子性。全局FE catalog与存储提交权威边界仍需在修订设计明确，不把FE存所有Delta键作为默认。

## 封存与扫描

热层按字节/更新分布、读合并成本和维护债务选择封存范围，使用版本/epoch固定输入；写入可继续进入新一代。按rowset/列/行位置组织不可变Delta segment，附版本、位置编码、列索引和校验；文件粒度合并多个小批，不逐cell/逐page创建文件。稀疏与密集块可用同一能力框架选择编码，不逐查询特判。

对提交截止版本H封存：先生成/持久化并校验文件，后原子发布新manifest，说明该文件确切覆盖的mutation集合/代际，而非只看一个时间戳。新快照对覆盖集合选择文件来源，避免再从热层重复应用；旧快照仍保有原热层native snapshot和旧manifest/文件租约。发布前失败为可回收孤儿；发布后故障须从权威manifest恢复。物理清除热键要晚于安全水位，且保留恢复和旧快照仍需的数据。

读取统一表示：选定快照的Base + 封存Delta + 热Delta + 本事务此前语句的私有修改。按列批量merge，对每个cell选择快照可见的最后修改；同语句sink写入不进入当前扫描。DELETE影响整行生命周期。物理层来源不能简单按“热层总覆盖文件”排序，必须比较可见版本与具体覆盖集合。

没有Delta的rowset/列跳过对应读取；维护带版本的覆盖摘要，扫描一次读取范围内的Delta而不是逐行点查RocksDB。文件min/max等剪枝统计须覆盖可见Delta，或有保守保底；不能仅用旧Base统计错误裁剪更新后的值。

## 合并、资源与验证

Delta小合并：多个Delta segment合为更少的列式Delta，不读写整个Base。Base合并：达到受证读合并代价/覆盖密度/空间债务后，把选定版本的Delta折入新Base列段，发布新manifest。优先支持只重写受影响列，但文件/rowset身份和行映射必须允许列级替换，否则不能冒称已有该能力。保留旧快照需要的文件/版本，GC以快照/租约及恢复安全边界为准。

热层设置独立而可审计的额度、封存带宽和债务上限；追赶不足时有界背压/资源错误，禁止无限内存增长或后台饥饿。不要直接给固定MiB/更新百分比阈值当作产品策略，先用成本和代表工作负载校准。长快照可能延迟GC，须暴露可观测保留量与限制。

必要验收：PK小批/大批、部分列/NULL、稀疏/密集/热点、Delete→reinsert、多chunk晚失败/rollback；热/封存/混合全值对拍与真实DataChunk向量计算；封存并发切换无漏重、旧快照、Base重写与更新竞争、commit UNKNOWN及各持久化窗口崩溃恢复；读写维护并发的墙钟/RSS/CPU/写放大、长快照释放后追赶。新结果未出现前，不用Kudu或旧专项成绩证明本实现已快。

参考：[Apache Kudu tablet设计](https://github.com/apache/kudu/blob/master/docs/design-docs/tablet.md)区分内存Delta、Delta文件，以及不重写Base的minor Delta compaction和包含Base的major compaction；仅借鉴职责和机制，不照搬其UNDO/REDO及全部格式。
