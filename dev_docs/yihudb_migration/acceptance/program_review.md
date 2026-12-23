# 程序与规范迁移整体审查

2026-12-08。一次全新上下文的独立审查，覆盖程序、协议、原生会话、客户端、定向测试、CMake、vendor清单/许可、Windows RSS工具及规范适配；排除另一主线的优化器实现和后续存储实施。审查为静态代码审查，不代替运行证据。

审查发现两项Important，均已修复：

1. 表格采样列宽为1、后续出现中文宽字符时，填充长度无符号下溢。先用窄采样/宽字符用例复现抛异常，再将物理列宽下限设为2并用饱和减法计算填充。原客户端不完整的手写Unicode表同时删除，复用仓库现有duckdb_utf8proc；希伯来组合字符及非法UTF-8反例覆盖。客户端仍不链接DuckDB引擎核心。
2. 原生会话将结果回调中的传输system_error转成SQL错误，可能向未写完的帧继续发送ERR。先验证回调异常被错误吞掉，再让system_error传播至服务端worker的连接关闭/清理路径；不尝试在损坏流上继续协议。

同一审查者复核上述两项已解决，指出utf8proc将CR/LF/tab计为零宽、但表格渲染为空格的后续问题；补反例后统一按一个空格计宽，维持换行折叠和有界包裹。无另行派发逐任务review。

最终Release定向：54项原生通过、0跳过（52项程序用例与2项原生事务对照），7项真实CLI通过，2项许可复制通过；包含独立MySQL客户端、显式开启新CBO的查询、客户端取消/超时及连接复用。原始日志及二进制/源码身份见[客户端回执](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/client.json)。

限制：真实Linux、交互终端视觉/编辑/密码/粘贴未运行；未跑full或sanitizer。现有release许可测试的Windows/MSYS平台失败及runner旧fixture失败未宣称通过，见[遗留待办](../遗留待办.md)。当前环境MySQL程序交付不代表RocksDB存储子计划已实施。
