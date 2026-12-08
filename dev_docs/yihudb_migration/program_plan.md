# MySQL程序与终端迁移实施计划

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans or the user-selected superpowers:subagent-driven-development. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 得到能通过原MySQL线协议访问当前原生DuckDB的dbserver/dbclient，流式、会话和终端行为正确。

**Architecture:** 协议/net纯共享库、每会话独立DuckDB Connection、原生QueryResultStream逐DataChunk输出；客户端与服务端引擎解耦。无FE或旧协调层。

**Tech Stack:** C++17/必要目标C++20、duckdb_static、replxx/indicators源码、原生Catch bundle与loopback Socket。

**Spec:** [design.md](design.md)§2—4、[总体计划](implementation_plan.md)Global Constraints全部适用。

## Global Constraints

纯协议不得链接DuckDB类型或旧LogicalType；产品不调用物化QueryResult::Fetch。只提取必要源码/许可，无嵌套.git/旧测试工具/数据；统一CRT，不修改全局C++标准或另一CBO主线。MySQL兼容限已确认协议/会话，SQL走DuckDB。

## Review Focus

- 巨包分帧/序号/整倍数结束帧与溢出：P1必须覆盖。
- 数值精度、二进制和NULL/空串：P2类型映射必须覆盖。
- 后部执行错误、慢客户端和多结果：P2/P3必须覆盖。
- 陈旧KILL QUERY打断新查询、失效事务：P3必须覆盖。
- stdout重定向、密码、UTF-8/历史编辑：P4必须覆盖，真实平台未测单列。

### P1：最小协议库、Socket和认证

**Files:** 创建`program/CMakeLists.txt`、`program/common/CMakeLists.txt`，提取`program/common/include/common/{net,proto}/*.h`及`src/{net,proto}/*.cpp`的实际闭包；去掉MySqlType对旧LogicalType的依赖。创建`test/program/CMakeLists.txt`、`test/program/test_mysql_wire.cpp`；修改根CMake和test/CMake仅增加受开关控制的接入。

**Interfaces:** 保留纯协议`dbserver::proto::ColumnDefinition/PacketHeader`、`ParsePacketHeader(const uint8_t *, PacketHeader *)`及认证hash/token接口；`net::Socket`为move-only RAII。新增`FrameReader(Socket &, uint64_t max_bytes)::Read(uint8_t expected_sequence)`与`FrameWriter(Socket &)::Write(span<const uint8_t>, uint8_t &sequence)`；输入为逻辑payload，跨帧流式发送、序号滚动，声明错误/断连合同。

- [x] 在`test_mysql_wire.cpp`写`[mysql_wire]`断言：lenenc边界250/251/65535/65536、NULL区别、乱序帧、恰好0xFFFFFF后零结束帧、超过max时在分配前拒绝、累计接近UINT32_MAX不回绕；认证空/正确/错误token及challenge长度。
- [x] 原生bundle注册`duckdb_add_test_bundle(yihudb_program_tests SOURCES ... LINK_LIBRARIES ...)`，先确认缺失功能的RED，不把构建缺目标当行为RED；基础编解码可先移入最小可编译壳再建立行为反控。
- [x] 只提取net/proto所需源码，移除旧task代号/FTXUI注释和旧引擎类型；hash优先审计mbedtls，不满足则明确依赖，不静默降弱随机/校验；FrameReader用减法上限检查，FrameWriter不组装额外整包frames。
- [x] 构建bundle，按总体计划runner先list再运行`[mysql_wire]`，全部边界通过；核对依赖图无Velox/GPOS/旧numeric。显式提交P1。

### P2：原生DuckDB会话与类型/流式结果

**Files:** 创建`program/dbserver/{CMakeLists.txt,include/dbserver/engine/duckdb_session.hpp,src/engine/duckdb_session.cpp,src/engine/mysql_type_mapping.cpp}`及`test/program/test_duckdb_session.cpp`；新增类型映射头在同目录。

**Interfaces:** `DuckDbSession(duckdb::DuckDB &)`独占Connection；`Execute(const string &sql, ResultConsumer &consumer)`同步逐statement消费；consumer接names/types、`const DataChunk &`、命令完成/错误，回调不可保留裸chunk。`ToMySqlColumn(const LogicalType &, const Identifier &name)`返回纯ColumnDefinition；本文件唯一负责映射。

- [ ] 写`[mysql_session]`测试：两会话search path/事务独立；SELECT多chunk结果；后部CAST失败无成功结束；整数/unsigned/HUGEINT/DECIMAL/NULL/空串/BLOB/时间/嵌套输出声明及值；DDL/DML必须完成后返回affected rows。
- [ ] 运行确认RED；按当前`Connection::Submit`构造`QueryResultStream<ChunkFormat>`，提交前错误与drain后错误分开，多statement使用原生ExtractStatements逐个执行；不要旧SendQuery假设或QueryResult::Fetch物化。
- [ ] 按类型ID/参数集中映射并用原生转换精确输出，不用类型名字符串识别；不支持精确MySQL表示时显式按字符串声明。
- [ ] 运行`[mysql_session]`及原生结果/事务相邻控制；观察首次结果之前未收集全部行，保留所有权计数。显式提交P2。

### P3：服务端握手、真实会话、取消和loopback

**Files:** 提取/重构`program/dbserver/src/{main.cpp,net/listener.cpp,handler/mysql_dispatcher.cpp,session/session_registry.cpp,session/query_control.cpp}`及相应窄头；创建`test/program/test_mysql_server.cpp`。

**Interfaces:** `MySqlServer(DuckDB &, ServerOptions)::Start()/Stop()/BoundPort()`；测试绑定loopback端口0；SessionRegistry持`connection_id`和`query_generation`，控制操作验证用户/当前generation；engine由P2提供，不带旧Engine/远程exchange/Raft。

- [ ] 写`[mysql_server]`真实loopback测试：握手/认证/错误凭据、QUERY/PING/INIT_DB、USE/DATABASE、autocommit/BEGIN/COMMIT/ROLLBACK、双会话隔离、多结果/后部错误、KILL后同连接复用、陈旧generation拒绝、server timeout、断连rollback、慢读者期间另会话可查询；每个测试设有界等待并在失败时join/cleanup。
- [ ] 运行RED；重构main/dispatcher/registry接P1/P2，能力位只发布已实现合同；USE/SET兼容结构化处理不吞任意SQL；可取消任务不在信号handler做I/O；读取状态位来自真实Connection。
- [ ] 构建dbserver及bundle，执行`[mysql_server]`与P1/P2控制；检查取消后无悬挂会话/thread，慢客户端内存有界。显式提交P3。

### P4：vendor和dbclient终端闭环

**Files:** 创建`third_party/replxx`、`third_party/indicators`实际源码/许可和`SOURCE_MANIFEST.json`，只提取编译必要文件；迁移重构`program/dbclient/{CMakeLists.txt,include,src}`；创建`test/program/test_mysql_client.cpp`、`test_terminal_output.cpp`。README更新失效参数/测试入口。

**Interfaces:** 保留`dbclient::session::ResultConsumer`有界批次/Discard/Abort合同及`MySqlConnection`窄接口；repl/打印不依赖duckdb_static。QueryMonitor通过P3控制连接取得真实进度/取消，未知总量indeterminate。

- [ ] 冻结vendor来源commit、源码文件哈希和完整许可（replxx不能照旧README误写MIT）；精简CMake目标级配置，不全局改BUILD_SHARED_LIBS/CRT/安装导出；旧Git/示例/build不迁。
- [ ] 写`[mysql_client]`与`[mysql_terminal]`：多结果/Discard排空/Abort、CSV/TSV精确NULL/引号/换行、table有界采样、NO_COLOR及非TTY无ANSI、stdout仅结果、SQL累积/粘贴/UTF-8/密码无历史；先RED再迁移修复。真实TTY验收与无终端测试分开。
- [ ] 迁入现有客户端源，移除旧测试driver/参数和路径；针对P3服务端跑真实查询、超时/Ctrl-C等价控制链及同连接重用。不复制ConPTY/Python工具；必要当前平台人工终端检查记录未测边界。
- [ ] 使用现有bundle执行P1—P4定向，复用当前许可打包测试；核实dbclient不链接服务端引擎，编译dbserver/dbclient和新bundle，README命令实际可用，显式提交P4。

本子计划退出：原生DuckDB backend已可独立提供MySQL程序服务，以上核心协议/会话/流式门有证据；这不代替存储子计划或Linux真实平台验收。
