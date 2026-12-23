# yihudb 成果迁移：源码审计与范围决策

日期：2026-12-08。状态：迁移前源码审计基线。用户已逐项确认主要架构选择，最新设计见[design.md](design.md)、[已定口径](decisions_and_open_items.md)。以下早期承载建议按历史审计保留，不能覆盖后续Base文件/Delta仅RocksDB及本轮不做FE的决定；产品代码尚未迁移。

## 用户目标

新产品在本仓库基于 DuckDB 二次开发。迁移原 yihudb 的 dbclient/dbserver 与既有 MySQL 协议；将 replxx、indicators 源码纳入 third_party，取消独立 Git 仓库维护。协议后端使用本仓库原生 DuckDB，迁移过程中重构旧有不良边界。开发规范迁入 dev_docs，修正背景、工程名、路径和现场口径。旧数据集、测试工具不迁移，优先使用 DuckDB 测试体系。RocksDB 新存储迁移并适配，以 DuckDB 内部 DataChunk 输入，保留原生存储，先优化 RocksDB 后端。

## 本次实际现场

- 新仓库：D:/mywork/projects/cpp/duckdb；审计起点 eff540721a145ce83ed64bf79b270ca7ffd4d738，分支 cbo_20261204。开始审计时已跟踪文件没有未提交改动；最终实施前必须重新核实，不能据此假定另一开发主线未继续更新。
- 来源：E:/mywork/projects/cpp/yihudb，暂停提交 a81b9c3987193bceab22da8cbc02a3735b1caa6d。原扫描优化专项继续暂停，不恢复其资源调查或测试。
- 当前 CPU：Intel Core i9-9900K；D盘：HP SSD EX920 1TB、NVMe，卷可用 666953584640 字节（审计时刻）。用户已明确 D盘为 SSD。源码/构建位置必须按环境探测，盘符不作为跨机器常量。
- 新仓库默认 C++17、MSVC静态CRT；旧存储含 std::span/stop_token/C++20。不能无审计地搬入旧全局 CMake、/MD、vcpkg triplet或修改新仓库全局标准。确定存储目标C++20边界和统一CRT后再配置独立构建目录。
- 新优化器主线入口 [专项首页](../new_optimizer/README.md)、[接口合同](../new_optimizer/reference/interface_contracts.md)、[原始实施方案](../new_optimizer/history/implementation_plan.md)；不编辑其 Memo/规则/成本/计划入口或重置它的状态。该目录部分现场记录是换机历史，当前源码事实优先。

## 已审计的复用基础与缺口

| 范围 | 可复用内容 | 不迁移或必须改写 |
| --- | --- | --- |
| program/dbclient | MySqlConnection、ResultConsumer流式批次、终端打印、SQL累积、LineEditor、QueryMonitor、密码输入、终端样式 | 旧测试driver/ConPTY工具、旧数据依赖、旧CMake分级函数；进度需接真实DuckDB进度，不能伪造split/百分比 |
| common协议与网络 | common/src/net/Socket.cpp、proto/MySqlPacket/Auth/Handshake/Command/Error/ResultSet及必要头 | 整个common目标使用GLOB，含数值/统计及OpenSSL依赖，不可整体搬；MySqlType引用旧LogicalType，映射移到DuckDB适配层，纯协议只认协议列定义 |
| dbserver | Listener、握手/分帧、会话概念、取消/deadline与错误协议语义 | Engine.h暴露Velox、旧storage绑定、分布式exchange/coordinator；EngineAdapter使用DecodedVector。重写Engine/adapter/main的后端边界，不带GPORCA/GPOS/Velox/旧catalog/解析器/远程执行及Raft控制面 |
| storage | Tablet、ColumnBatch、cursor/ReadView、Delta/bitmap、codec、统计、maintenance/native resources、请求预算 | 不复制storage整个CMake和bench/tests；不以旧行Value逐格转换作为最终DataChunk写入路径；失败、取消、租约与预算所有权要保留 |
| storage_common | memory admission、列向量/谓词、sha256等实际依赖闭包 | 是否保留自定义中间表示须按codec/Delta接口逐项审计；新增公共抽象前检查DuckDB allocator/vector/filters，不平行造另一套执行框架 |
| translator_duckdb | StorageColumnBatch.cpp已有列批拷贝机制可参考 | RocksTableFunction.h依赖naucrates/旧ScanReadMode及yihudb_execution命名空间，不整体迁；源DataChunk/Vector API已变化，不能通过简单替换namespace假装适配 |
| DuckDB原生 | StorageExtension、Catalog/TableCatalogEntry、TransactionManager、TableFunction、原生物理写入计划、Allocator/BufferManager与测试runner | 保留原生存储；不在MySQL服务端另写SQL解析/优化器，不绕过正在重构的原生规划入口 |

代表性源码依据：src/include/duckdb/storage/storage_extension.hpp 提供attach和transaction manager factory；catalog/catalog.hpp提供PlanInsert/PlanUpdate/PlanDelete等；table_catalog_entry.hpp提供GetScanFunction/GetStatistics；common/types/data_chunk.hpp与Vector迭代器/Writer是本仓库当前批接口。遵守根AGENTS对新Vector API的要求。

## 接入方案与待确认边界

推荐将RocksDB做成仓内独立StorageExtension，通过 `ATTACH ... (TYPE rocksdb)` 选择存储catalog，原生catalog照常使用；普通SQL走DuckDB绑定、优化和执行，RocksDB提供批量扫描及写入。相比仅提供表函数/私有写入函数，这能满足完整SQL能力接入，避免以后再重做catalog与事务边界。直接替换原生StorageManager不符合用户保留原生存储的要求。

用户已确认采用前者：本轮包含普通DDL/DML及事务接线；仅迁移DataChunk读写/扫描不得冒称“全面接入完成”。详细设计批准前不写产品代码或复制第三方源码。

DataChunk输入须处理flat/constant/dictionary、NULL、字符串生命周期和切片。旧列类型主要BIGINT/DOUBLE/BOOLEAN/VARCHAR、主键INT64/VARCHAR；不把这称为DuckDB全部类型。未支持类型须在DDL/绑定阶段明确拒绝，不能静默转文本或降精度；类型扩展与持久化格式演进需独立设计。输出复用原生Vector/Writer，允许明确有界拷贝，不用悬空引用追求表面零拷贝。

旧Tablet::Mutate当前在单tablet操作内立即提交RocksDB WriteBatch，OperationId收据与ReadView不是DuckDB多语句事务。不能对每个输入DataChunk立即提交后给SQL返回ROLLBACK成功。需要设计事务私有写集、读己之写、冲突/取消、完整语句提交、失败回滚与恢复边界。跨tablet/跨catalog原子性及2PC仍未决，不能借本次适配擅自承诺或降级。协调协议属于需明确设计的工作，不把DuckDB事务回调接口本身当作已实现原子性。

MySQL只承诺既有线协议/已确认会话兼容，普通SQL使用DuckDB语义；USE/SELECT DATABASE()/autocommit/KILL QUERY与查询进度必须从真实连接状态实现。每个协议会话独立Connection、进程共享DatabaseInstance；不得全会话共享Connection或把整结果先物化到旧行容器。服务端结果类型映射集中按DuckDB类型ID/参数实现，精度、NULL、无符号、二进制/时区等显式定义；认证、能力位、错误/连接复用继续守协议合同。

旧Dispatcher::ReadPacket使用uint32累加逻辑包大小，尚未验证其溢出边界；迁移时用减法界限检查/size_t并补分帧/序号/超限断言。旧SendPayload另组装完整frames，需审计大结果复制与慢客户端背压。以上为代码审计候选，尚无复现测试，不写成已修复缺陷。

## 第三方来源与许可

| 库 | 来源当前commit | 处理要求 |
| --- | --- | --- |
| RocksDB | dd25101f21944f7edf5a8b83d3879995f53f793e | 审计分叉/本地改动，保留COPYING、LICENSE.Apache、LICENSE.leveldb与实际依赖；是否全部源码vendoring在设计中列明 |
| replxx | 975d3bdd9b3e5f8b96797944701f46d400b063f8 | third_party下提取实际库源码、头与构建需求，保留全部许可；原README笼统称MIT与实际LICENSE.md不符，不能照搬标签 |
| indicators | f2a0783140ab90ca0a8f01bf92c0adaaa5e9fa4e | header-only源码与MIT许可纳入third_party，不复制独立仓库的.git/build/演示 |

审计时三库已跟踪文件无本地修改；正式提取仍须核实未跟踪源码及依赖闭包、生成文件和全量指纹。既有DuckDB third_party已有lz4、mbedtls等；先评估重用，不能为协议或存储无条件引入第二套压缩/加密库，也不能因替换依赖损坏已有校验/持久化合同。遵循当前发布许可/NOTICE收集机制。

## 开发规范迁移分类

新权威规范放dev_docs，根AGENTS保持可发现入口并协调现有DuckDB规范，不能形成两份冲突权威。保留：通用机制/先审计复用、预算/稳定性底线、性能取证/同状态ABBA及资源权衡、正确性与相邻回归、目标平台原生验收、UTF-8、未决不掩盖、必要节点才full、Linux代理sanitizer需明确批准、分布式可扩展合同与单机性能目标。

改写：GPORCA/Velox层次改为本仓库DuckDB原生前端/新CBO/物理执行/存储职责；dev_tasks改为dev_docs专项入口；格式遵循DuckDB；构建按新CMake实际目标、标准/CRT和本机SSD，历史盘符只作现场样例。环境开关只列当前代码实际消费项，不搬数百个旧YIHUDB_*开关或不存在的旧lint工具。

暂存为历史/未决：旧Velox/ORCA具体类型/计划约定、静态glibc发行、旧full查询编号与工具命令、旧暂停专项P0/UNKNOWN/RSS调查、跨tablet事务方案等。需保留来源指针和分类理由，不能删除未决风险，也不让失效旧实现细节控制新代码。

## 验收方式与后续文档

优先扩展DuckDB sqllogictest和Catch runner，使用SQL生成小型临时数据；协议层必要的字节/Socket断言也纳入现有C++测试框架。不复制原测试数据、Python/PowerShell测试工具、bench harness或历史大证据。新协议实现仍须具备认证/分帧/错误/取消/连接复用和流式资源测试，不能因为不搬旧工具就省略验证。

设计确认后形成同目录设计与实施计划，分别覆盖协议/终端、规范/依赖、存储DataChunk及原生SQL集成。记录退出判据、依赖闭包、任务顺序、正确性/资源/回归证据与未测平台；不改变新优化器专项状态或默认选择。不将旧暂停优化的性能结论算作新仓库验收。

S1实际提取结果：固定dd25101f的951份生产源码、头及许可文件，另有4份本地构建/来源文件，无嵌套Git。剔除原库清单中的CLI/dump/stress及测试生成器，仅保留核心sync-point机制。3份本地源码适配用于复用DuckDB LZ4及如实校验HC能力；全部文件的原始/适配哈希和Git blob已核对。精确复用判断、Base/Delta选择见[存储合同](storage_contracts.md)，完整来源见[source_manifest.json](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/source_manifest.json)与[依赖清单](../../third_party/rocksdb/SOURCE_MANIFEST.json)。旧THIRD_PARTY_ROCKS.md中的8d2149不是实际提取版本。
