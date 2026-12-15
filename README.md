# bbtools-coroutine

Linux 上的 C++17 有栈协程库。它用 Boost.Context 切换协程，让应用以顺序代码等待通道、定时器和受支持的阻塞 I/O；它不提供网络协议或业务框架。

**使用本库，只读 [调用手册与 API 参考](docs/guides/api-reference.md)。** 第一节从一份完整的 `app.cc` 开始，给出编译命令和预期输出；后面有架构图、启动时序、接口选择、返回码及所有权约束。把这个文件交给编码 Agent 即可，不需要安装仓库 skill。

要看具体场景，打开[可运行示例](examples/README.md)：按任务直接找到 `.cc`、CMake 目标、运行条件和预期输出。

## 获取与安装

需要 Linux、C++17 编译器、CMake、Ninja 和 Boost ≥ 1.90（含 `context`）。库已自带所需的 `bbt/core` 子集和 `bbt/pollevent`，不需要另装 bbtools-core。只想试用时，按调用手册构建即可，不必安装。需要安装到用户前缀时：

```bash
git clone --recurse-submodules https://github.com/yqm-307/bbtools-coroutine.git
cd bbtools-coroutine
flock /tmp/bbt-build.lock ./scripts/install/install.sh
```

默认前缀 `~/.local`，可用 `BBT_INSTALL_PREFIX` 指定；卸载时对 `scripts/install/uninstall.sh` 使用同一前缀。

## 修改本库时再读

| 任务 | 文档 |
| --- | --- |
| 理解设计约束、核对术语 | [核心运行时契约](docs/architecture/core-runtime-contract.md) · [运行时术语表](docs/guides/glossary.md) |
| 检查协程调用、挂起点与生命周期 | [协程检查指南](docs/guides/safety-check.md) |
| 编写实现、示例或新增文档 | [仓库约定](docs/conventions.md)（§8 给出文档存放位置） |
| 开发、选测试、排查 CI 或发布 | [开发流程](docs/guides/development.md) · [测试与验收](docs/guides/testing.md) · [CI](docs/guides/ci.md) |
| 分析性能或确定协程栈大小 | [性能指南](docs/guides/performance.md) · [栈预算工具](docs/guides/stack-budget.md) |
