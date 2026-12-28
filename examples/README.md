# 可运行示例

接口签名和使用约束见[调用手册](../docs/guides/api-reference.md)。本页只列能运行的程序；从仓库根目录构建，选一行，把目标名换进下面两条命令：

```bash
cmake -S . -B build/examples -G Ninja -DNEED_EXAMPLE=ON -DCMAKE_CXX_COMPILER_LAUNCHER=ccache
flock /tmp/bbt-build.lock cmake --build build/examples --target coroutine --parallel 2
./build/examples/bin/examples/coroutine
```

## 不需要外部服务

| 任务 | 目标 / 完整源码 | 运行时看什么 |
| --- | --- | --- |
| 启动子协程并等结果 | [coroutine](coroutine/main.cc) | `worker result: 42`；完成信号来自 Chan，不是 `yield` 或 `sleep`。 |
| 顺序等待与延迟投递 | [async](async/main.cc) | `published: 42`；两次 `await` 后返回只移动值，`fire` 的完成另发通知。 |
| 比较缓冲和零缓冲交接 | [chan](chan/main.cc) | `capacity 2: total 60`、`capacity 0: total 60`；生产者关闭后用 `Read()` 排空。 |
| 等多个缓冲通道 | [select](select/main.cc) | `case 1: 42`；本例让通道保持打开。 |
| 加锁读写共享状态 | [comutex](comutex/main.cc) | `snapshot: 3`；读锁、写锁在不同作用域释放，不持读锁升级。 |
| 唤醒已登记的等待者 | [cocond](cocond/main.cc) | `waiter notified`；本例靠单 worker 建立先后，多 worker 不可依赖注册顺序。 |
| 固定并发、按栈规格路由 | [copool](copool/main.cc) | `sum of squares: 14`、`routed stack: 131072 bytes`；先收结果，再从池外 `Release()`。 |
| 等待定时器或登记回调 | [waitfor](waitfor/main.cc) | `main coroutine resumed`、`timer callback ran`；前者恢复当前协程，后者另起协程。 |
| 接入 fd 或第三方回调 | [socketpair_adapter](socketpair_adapter/main.cc) | `fd readable: x`、`callback result: 42`；先登记再投递，允许对方同步完成。 |

## 本地网络和可选依赖

- **TCP Echo**：构建 [echo_server](echoserver/server.cc) 和 [echo_client](echoserver/client.cc) 两个目标，在两个终端先后运行。服务端监听 `127.0.0.1:10010`；客户端输出 `echo: hello` 后退出，服务端用 `Ctrl+C` 停止。代码演示短写、按长度收满、每连接一个协程，不是有连接数限制与优雅停机的生产模板。
- **Redis**：[co_with_hiredis](redis/main.cc) 仅在找到 hiredis 开发包时构建。只对专用本机测试 Redis 运行：端口默认 `6379`，用 `BBT_EXAMPLE_REDIS_PORT` 覆盖。每个池任务独占一个连接，会写带短期 TTL 的测试 key；预期 `Total successful operations: 10000` 和 `Total errors: 0`。
- **MySQL**：[co_with_mysql](mysqlpp/main.cc) 仅在找到 mysqlclient 开发包时构建。使用专用 `127.0.0.1:3306` 测试服务及低权限用户，通过 `BBT_EXAMPLE_MYSQL_USER`、`BBT_EXAMPLE_MYSQL_PASSWORD` 配置。原生主线程回调先做只读探针 `SELECT 1`；输出 `native setup: SELECT 1 -> 1` 后才提交主协程并输出 `main coroutine started`。
- **Lua 5.4 外部协程**：[lua_pure](lua/pure_lua.cc)、[lua_cpp_mixed](lua/lua_cpp_mixed.cc) 与 [lua_sync](lua/lua_sync.cc)（共用极简宿主 [MiniLuaHost.hpp](lua/MiniLuaHost.hpp)）仅在找到 Lua 5.4 头文件与库（或传入 `BBT_LUA_INCLUDE_DIR`/`BBT_LUA_LIBRARY`）时构建。`lua_pure` 演示两个纯 Lua 协程经共享通道协作并输出 `pure lua total: 60`；`lua_cpp_mixed` 演示 C++ 原生协程与 Lua 外部协程经共享 `CoSignal` 与 `Chan` 互通并输出 `lua + cpp mixed total: 30`；`lua_sync` 演示 Lua 与 C++ 共享 `CoMutex` 跨 `yield` 互斥及 `CoSelect` 多路选择/超时并输出 `lua sync example done`。

`stack_budget/` 是[两阶段栈预算工具](../docs/guides/stack-budget.md)，不是应用入口示例。
