# bbtools-coroutine

基于 Boost.Context 的 Linux C++17 有栈协程库。用同步顺序代码编写并发任务、通道通信、定时器与阻塞 I/O 等待，不捆绑上层网络协议或业务框架。

## 核心特性

- **有栈协程与多线程调度**：基于 Boost.Context（`fcontext`）切换上下文，工作线程调度受管协程，支持协程内 `bbtco_yield`、`bbtco_sleep` 与 `bbtco_defer`。
- **结构化入口与显式挂起标注**：提供 `BBTCO_MAIN` 系列应用入口、`bbtco` 任务派发，以及 `bbt_co_async` / `bbt_co_bind` / `bbt_co_await` / `bbt_co_fire` 显式标注与组合可能挂起的操作。
- **并发与同步原语**：提供有缓冲/无缓冲通道 `Chan` 与多路选择 `CoSelect`，以及协程感知的 `CoMutex`、`CoRWMutex`、`CoCond`、`CoSignal` 和固定并发路由池 `CoPool`。
- **事件等待与阻塞系统调用 Hook**：通过 `CoPoller` / `EventLoop` 支持 fd 事件等待，并在受管协程中通过 Hook 将受支持的阻塞系统调用（socket、定时等待、poll/select、DNS）转为协程挂起让出线程。
- **轻量独立**：内置所需的 `bbt/core` 子集与 `bbt/pollevent`，无需额外安装 `bbtools-core`。

## 快速上手

```cpp
#include <cstdio>
#include <bbt/coroutine/coroutine.hpp>

using namespace bbt::coroutine;

int bbtco_main()
{
    auto result = Chan<int, 1>();
    bbtco [result]() { (void)result->Write(42); };

    int value = 0;
    if (bbt_co_await result->Read(value) != 0)
        return 1;
    std::printf("result: %d\n", value);
    return 0;
}

BBTCO_MAIN()
```

完整的构建、链接命令与预期输出见 [调用手册：第一个可执行程序](docs/guides/api-reference.md#第一个可执行程序)。

## 环境要求与安装

- **环境要求**：Linux、C++17 编译器、CMake ≥ 3.16、Ninja、Boost ≥ 1.90（需包含 `context` 组件）。
- **接入下游工程**：包含 `<bbt/coroutine/coroutine.hpp>`，链接 `bbt_coroutine` 与 `-pthread`；使用 `bbt_co_bind` 等宏时开启 `-Werror=return-type -Werror=unused-result`。

只想试用时按调用手册直接构建即可，无需安装；需要安装到用户目录时执行：

```bash
git clone --recurse-submodules https://github.com/yqm-307/bbtools-coroutine.git
cd bbtools-coroutine
flock /tmp/bbt-build.lock ./scripts/install/install.sh
```

默认安装到 `~/.local`（`include/` 与 `lib/libbbt_coroutine.so`），可通过 `BBT_INSTALL_PREFIX` 指定前缀；卸载时使用同一前缀运行 `./scripts/install/uninstall.sh`。

## 文档与示例

| 想看什么 | 入口 |
| --- | --- |
| 完整入门、执行模型、API 签名、返回码与所有权约束 | [调用手册与 API 参考](docs/guides/api-reference.md) |
| 通道、select、锁、协程池、TCP Echo、Redis 等运行示例 | [可运行示例](examples/README.md) |
| 执行域、调度器与挂起点等概念定义 | [运行时术语表](docs/guides/glossary.md) |

## 贡献与许可

- 参与本库开发与测试请参考 [开发流程](docs/guides/development.md)。
- 本项目基于 [Apache License 2.0](LICENSE) 开源。
