# Base读取分项画像

2026-12-15。P1/T2/T3的诊断切片，目标是区分低重复文本的IO准入与文件调用成本；没有开启缓存、放宽限流、改变认证/持久格式/数据模型或线程调度。

## 原生缓存复用审计

检索BaseSegmentReader::ReadPage、ReadBase，以及DuckDB CachingFileSystem、ExternalFileCache、CacheBlock、FileBufferHandleGroup、ObjectCache和BufferPool。已有pin、缓存内容代际、ObjectCache淘汰和BufferPool计费可以复用；但cache_local_files默认false，原生缓存的文件校验信息在打开句柄时采集，已有CacheBlock仅DEBUG checksum，不是Base生产SHA认证证明。直接套读缓存并跳过SHA不足以保持原合同；不能默默开启全局本地缓存或让miss绕过原IO limiter。

当前原ReadBase先RequestToken再FileSystem::Read。复用ScanReadTimer增加base_io_grant_ns与base_payload_file_read_ns：仅payload调用传metrics，目录/页目录读取不混入。前者为原准入helper调用时间，包含检查/同步及可能的等待，不等于独占CPU或纯sleep；后者包含文件系统包装、内核和内存拷贝，不是纯物理磁盘时间。两者是原base_payload_read_ns的互斥子项，原父项保留。无limiter时grant计时为0，metrics关闭不读时钟；原grant/Read顺序及错误传播保持。

观测结构增加两个uint64计数器共16B，沿原cursor的64KiB控制预留，不新增资源权威或扩大配额，不声称零内存/CPU开销。原Profiler累计和导出同步；pipeline CSV尾追加两列，65→67，旧run的65列身份保留。

## 验证

公共scan_read_metrics.hpp依赖闭包六目标真实73步/148.972秒重建通过。base_read_split_green_01为7项/14秒、0skip、冻结通过，覆盖累计/禁用、失败不发布、Base目录/私有/损坏、预算与局部owner。原完整Base测试增加父子累计约束；再用已有无limiter的乱序重复Base probe测试验证grant为0、file-read为正且不超过父项，no_limiter_01为3项/5秒通过。追加测试后仅重链测试bundle，生产读取代码未变；诊断秒数仍绑定原inputs中的测试镜像，不冒充最终测试镜像。

仅补一次原低重复532480行/2RG/1文件窗口模式，entropy_01通过1项/27秒、0skip（driver29.297秒）。25记录/67字段、4份计划/4源、四次全值/NULL/列数/类型各9窗口/尾8192行，原65536上限与释放门通过；输入冻结、无8GiB停止线触发。所有行的两个子项之和不超过父项，正常计时记录新增字段均0。没有重复正式2.1M、容量矩阵或长稳。

| 独立诊断ms | API供数work | SQL数值work | SQL文本work |
| --- | ---: | ---: | ---: |
| payload读取父项 | 9.4814 | 2.4247 | 132.2124 |
| IO准入调用 | 0.1018 | 0.0592 | 125.0966 |
| FileSystem::Read调用 | 9.3004 | 2.3314 | 7.0711 |
| SHA认证 | 114.3902 | 7.0680 | 107.1549 |
| 解码 | 9.4017 | 4.1902 | 5.2063 |
| ReadData总计 | 148.0020 | 23.7965 | 256.4333 |

单次文本读取父项中绝大部分落在原IO准入调用，不能把132ms直接说成磁盘慢。此工作负载同样有约107ms的SHA认证；小档解码仅约5ms，当前证据不支持先继续优化字符串解码。

API work在完整窗口核验中穿插Native oracle请求，ReadData计时不含这些间隙，准入状态不同于连续供数。因此不能用148ms当纯供数底线。正常供数中位282.076ms，数值Rocks38.1875/Native3.8060ms、文本215.9490/10.3375ms；这些是当前热态观察，没有优化实现或稳定收益声明。

## 下一实施边界

读取语义按[Base缓存方案](Base缓存方案.md)等待A/B选择；以下为保留每次读取的B候选边界，并非已决定优先实现B。研究完整读入字节与已认证原字节完全相等时的SHA结论复用，先检索现有ObjectCache/BufferPool的淘汰、计费和owner，不造另一套无界map。原ReadBase/IO准入和每次新字节的损坏检测保持，memcmp相等证明不能替换为路径/mtime或弱摘要；缓存不可用、失效或准入失败回原SHA通路。原型须补篡改（含mtime不变）、缺失/淘汰、低预算、并发、取消及旧快照/GC门，且不阻止原文件退役。本切片尚未实现该候选，也未修改任何缓存默认值；真实CPU收益与额外常驻内存、对照回退要独立验收，125ms的准入成本不会因此自动消失。

整体P0/P1/P2与DML全量目标/条件聚合继续活跃，T4原边界和T6延期不变。F盘runs/base_read_split_*保存原始结果；源/六模块/cache/driver及小摘要在evidence/base_read_split_20261215a，[检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/storage_tuning/%E5%AE%B9%E9%87%8F%E5%8F%B0%E9%98%B6%E6%A3%80%E6%9F%A5%E7%82%B9.json)的payload_read_attribution记录身份。共享远端CBO任务恢复变更集成验证已通过，不将其core单测冒称本配置执行。


共享远端c9a3ab2b9bf/65cc71ec5c0已审查并正常合并：调度任务保留原应用的Native绑定游标/当前binding及尚未发布候选，Memo/作用域变更重建、完整完成才发布；原预算与停止路径保持。公共native_rule_adapter.hpp/rule_registry.hpp真实依赖闭包重建，merge_build_01六目标8步/51.903秒通过；merge_green_01为11项/13秒、0skip、冻结通过，含Base父子计时/无limiter、CBO实际源/列事实/staged/绑定与SQL多tablet。core C++仍OFF，不冒称新core游标恢复单测；源/六模块/cache与远端改动源归档base_read_split_merged_20261215a，原诊断仍绑定原冻结模块，不重复低重复/正式容量窗口。

共享远端6112282e97f已审查并正常合并：9d1af740729/8f396182d5d在原阶段预算中恢复候选发布与绑定依赖读取，完整完成才发布；c5f622a7103的BigObj/Unicode入口仅MinGW分支，当前MSVC不启用、不声称MinGW验收。公共头实际闭包重新编译，publish_merge_build_01六目标通过（日志最终124/125，117.816秒）；publish_merge_green_01为11项/12秒、0skip、冻结通过。core C++仍OFF；源/六模块/cache与对应远端源归档base_read_split_publish_merged_20261215a，原性能仍绑定原冻结模块。缓存A/B读取语义仍待明确选择，未改变生产读取行为；其他已授权P0/P1/P2继续。
