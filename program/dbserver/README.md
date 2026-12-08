# dbserver

通过MySQL文本协议访问当前DuckDB引擎。SQL使用DuckDB的语法、函数、catalog与事务语义；每个认证连接拥有独立的原生Connection，共享进程中的数据库实例。

开启`BUILD_YIHUDB_PROGRAMS=ON`后构建`dbserver`；Windows可执行文件在`<build>/program/dbserver/dbserver.exe`。构建现场和工具链见[构建附录](../../dev_docs/agents/build-and-sites.md)。

```text
dbserver --database :memory: --port 21108
dbserver --data-dir ./data --user root --password-hash <40位十六进制stage2-hash>
dbserver --database ./example.duckdb --query-timeout-ms 30000
```

默认监听`127.0.0.1:21108`，最多32个连接，用户`root`、空密码；默认持久文件为`data/yihudb.duckdb`。`--database`与`--data-dir`互斥，`:memory:`使用临时数据库。未知持久文件由原生引擎拒绝并保持原样。`--port 0`选择临时端口，启动日志输出真实端口；Ctrl+C请求停机，停机取消查询、唤醒Socket读取并回收所属线程。全部选项见`--help`。

支持握手、`mysql_native_password`、QUERY/PING/INIT_DB/QUIT、两种EOF协商、多结果与后段错误。TLS、prepared/binary协议等未实现能力不发布；不支持的命令返回明确错误。认证阶段payload最多64 KiB；认证后逻辑包默认64 MiB，可用`--max-packet-bytes`配置。慢客户端受`--send-timeout-ms`约束，默认5000 ms。

`USE`与INIT_DB真实选择DuckDB catalog/schema；`DATABASE()`由连接局部的原生macro读取`current_schema()`，`current_database()`仍表示catalog。`SET [SESSION] autocommit=0/1`改变真实事务行为，其模式跨COMMIT保留；BEGIN/COMMIT/ROLLBACK及事务失败后的ROLLBACK要求使用原生机制。GLOBAL autocommit、非字面量值和未支持设置明确拒绝；其他SET交给DuckDB。DDL遵循DuckDB的事务语义。

输出按DataChunk逐块消费、按行编码。signed/unsigned整数保留宽度与标志，128位整数和DECIMAL使用精确十进制，BOOLEAN输出0/1，BLOB输出原始字节并声明二进制类型。NULL与空串分别编码。日期/时间、时区、纳秒、无穷值和嵌套类型统一声明为字符串，保留DuckDB原生文本，避免较窄的MySQL时间类型丢失信息。

`--query-timeout-ms`复用原生`max_execution_time`，按每个原生statement执行；默认0。中断检查点、规划及不可中断区间的边界与原生设置一致。取消后可复用连接；已失效的显式事务须先ROLLBACK。

私有控制命令通过独立连接使用：

```sql
SHOW YIHUDB PROCESSLIST;
KILL QUERY 123 QUERY_ID 456;
```

进度列为`ConnectionId, QueryId, State, ElapsedMs, RowsOutput, ProgressPercent`，只返回同一认证用户的会话；进度来自原生接口，未知值为-1。携带QueryId的取消会拒绝陈旧代际；标准`KILL QUERY 123`指向服务端收到请求时该连接的活动查询。

验证使用原生Catch bundle的`[mysql_wire]`、`[mysql_session]`、`[mysql_server]`和`test/program/test_program_cli.py`，输入由测试生成。当前平台的实际证据见[专项入口](../../dev_docs/yihudb_migration/主跟踪文档.md)；Linux及真实交互平台单独验收。
