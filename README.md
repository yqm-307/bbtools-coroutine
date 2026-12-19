# bbtools-coroutine

[![CI](https://github.com/yqm-307/bbtools-coroutine/actions/workflows/ci.yml/badge.svg)](https://github.com/yqm-307/bbtools-coroutine/actions/workflows/ci.yml)
[![内存检测](https://github.com/yqm-307/bbtools-coroutine/actions/workflows/memcheck.yml/badge.svg)](https://github.com/yqm-307/bbtools-coroutine/actions/workflows/memcheck.yml)
[![Docs](https://github.com/yqm-307/bbtools-coroutine/actions/workflows/docs.yml/badge.svg)](https://yqm-307.github.io/bbtools-coroutine/)
[![C++17](https://img.shields.io/badge/C%2B%2B-17-blue.svg)](CMakeLists.txt)
[![Platform](https://img.shields.io/badge/Platform-Linux%20%7C%20Windows%20x64-lightgrey.svg)](docs/guides/windows-support.md)
[![License: Apache-2.0](https://img.shields.io/badge/License-Apache--2.0-blue.svg)](LICENSE)

面向 Linux（主平台）与 Windows x64（MSVC）的 C++17 有栈协程运行时库。基于 Boost.Context（`fcontext`）与多线程工作窃取调度器，让应用以同步顺序代码编写并发任务、通道通信、定时等待与阻塞 I/O，不捆绑上层网络协议或业务框架。

## 核心能力

- **有栈协程与多线程调度**：基于 Boost.Context（`fcontext`）切换上下文，工作线程维护本地就绪队列并配合全局队列完成负载均衡与任务窃取，支持协程内 `bbtco_yield` 与 `bbtco_sleep`。
- **结构化入口与显式挂起标注**：提供 `BBTCO_MAIN*` 应用入口、`bbtco` 任务派发，以及 `bbt_co_async` / `bbt_co_bind` / `bbt_co_await` / `bbt_co_fire` 显式标注并组合可能挂起的操作。
- **并发原语与协程池**：提供有缓冲/无缓冲通道 `Chan` 与多路选择 `CoSelect`，以及协程感知的 `CoMutex`、`CoRWMutex`、`CoCond`、`CoSignal` 和固定并发路由池 `CoPool`。
- **事件等待与系统调用 Hook**：通过 `CoPoller` / `bbt::pollevent::EventLoop` 驱动 socket 与定时器事件（Windows 支持显式 TCP/UDP socket 等待，见 [Windows 平台支持指南](docs/guides/windows-support.md)）；Linux 上额外在受管协程中将受支持的阻塞系统调用（socket、定时等待、`poll`/`select`、DNS）转为协程挂起让出线程。
- **零外部 core 依赖**：内置所需的 `bbt/core` 子集与 `bbt/pollevent`，无需另行安装 `bbtools-core`。

## 工程保障与适用边界

### 质量与安全保障

- **编译与静态安全检查**：支持 `BBT_COROUTINE_ENABLE_SAFETY_CHECK=ON` 启用协程静态安全检查（`coroutine_safety_check`），检查协程上下文与跨执行域调用；配合 `-Werror=unused-result` 拦截直接丢弃的 `bbt_co_bind` 返回值。
- **固定栈复用与 Valgrind 感知**：`StackPool` 按页对齐尺寸与保护属性分桶复用栈空间；构建开启 `NEED_VALGRIND=ON` 时自动向 Valgrind 登记协程栈区间，支持常规 Memcheck 检测。
- **持续 CI 门禁**：PR 按变更范围执行 Release 构建、安全检查、smoke 测试、必要的 focused 回归与基线性能对照；定时执行 Valgrind Memcheck，发布前通过 Release Gate 执行疲劳压测与真实客户端验收。

### 设计边界（Non-Goals）

- **平台与职责边界**：Linux 为主平台；Windows x64（MSVC，默认 `STATIC`）支持核心调度、并发原语、定时器与显式 socket I/O-wait，但**不提供**透明全局 Winsock Hook 或非 socket 通用句柄等待（详见 [Windows 平台支持指南](docs/guides/windows-support.md)）。不承载上层网络/RPC 框架。
- **进程寿命调度器**：运行时、`StackPool` 与 `CoPoller` 为进程寿命对象，不提供业务 `Stop()`；`bbtco` 启动的任务为 detached，应用须在 `bbtco_main` 返回前自行收齐必要结果与资源。
- **Hook 覆盖边界**：仅在受管协程中将受支持的阻塞系统调用转为协程挂起，不自动保证第三方客户端库的线程安全，也不允许在协程内阻塞等待原生线程锁或 `std::future::get()`。

## 架构与运行时序

### 总体架构

```mermaid
flowchart TB
    App["应用层 (bbtco_main / BBTCO_MAIN)"]
    Syntax["语法与并发原语 (bbtco · bbt_co_await · Chan · CoSelect · CoMutex · CoCond · CoPool)"]
    Sched["Scheduler 调度中心 (全局队列 · 负载均衡 / 任务窃取)"]
    Proc["Processer 工作线程 (本地就绪队列 · 协程 Resume / Yield)"]
    Ctx["Coroutine & StackPool (Boost.Context fcontext 上下文 · 固定栈复用)"]
    IO["事件与系统调用拦截 (Hook · CoPoller / bbt::pollevent EventLoop)"]

    App --> Syntax
    Syntax --> Sched
    Syntax --> IO
    Sched --> Proc
    Proc --> Ctx
    IO -->|FD / 定时器就绪唤醒| Sched
```

### 启动、挂起与唤醒时序

```mermaid
sequenceDiagram
    participant N as 原生主线程
    participant R as RuntimeMain / Scheduler
    participant P as Processer 工作线程
    participant C as 主协程 / 子协程
    participant E as Chan / CoPoller

    N->>R: BBTCO_MAIN 启动调度器并提交主协程
    R->>P: 派发主协程执行
    P->>C: Resume 进入 bbtco_main
    C->>R: bbtco 派发子协程（进入任务队列）
    C->>E: Read / 阻塞 I/O / 定时等待（未就绪则挂起）
    E-->>P: 挂起当前协程并 Yield 回工作线程
    alt 通道同步唤醒
        P->>C: 调度子协程执行
        C->>E: Write 交付结果
        E-->>R: 唤醒通道等待协程入队
    else IO 或定时器唤醒
        R->>E: 驱动 CoPoller / EventLoop 轮询
        E-->>R: FD / 定时器就绪并唤醒等待协程入队
    end
    R->>P: 调度恢复原协程继续执行
    C-->>R: bbtco_main 返回退出码
    R-->>N: 返回退出码结束原生 main
```

## 快速上手

```cpp
#include <cstdio>
#include <bbt/coroutine/coroutine.hpp>

using namespace bbt::co;

int bbtco_main()
{
    auto result = sync::Chan<int, 1>::Create();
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

## 示例与核心特性展示

仓库的 [`examples/`](examples/README.md) 目录按特性提供了独立可运行程序；除了 `BBTCO_MAIN` + `Chan` 最小入口，还涵盖以下核心能力（含 [`bbt_co_async` / `bbt_co_bind` / `bbt_co_fire`](examples/async/main.cc) 显式挂起组合、[`Chan`](examples/chan/main.cc) 有/零缓冲交接与 [`CoPool`](examples/copool/main.cc) 栈路由）：

| 核心特性 | 示例目标与源码 | 演示内容 |
| --- | --- | --- |
| 协程派发与挂起 | `coroutine` · [examples/coroutine/main.cc](examples/coroutine/main.cc) | `bbtco_desc`、`bbtco_yield` 与 `bbtco_sleep` |
| 显式异步与延迟投递 | `async` · [examples/async/main.cc](examples/async/main.cc) | `bbt_co_async`、`bbt_co_await`、`bbt_co_bind` 与 `bbt_co_fire` |
| 缓冲 / 零缓冲通道 | `chan` · [examples/chan/main.cc](examples/chan/main.cc) | `Chan` 有/无缓冲交接、`Close()` 后 `Read()` 排空 |
| 多路复用选择 | `select` · [examples/select/main.cc](examples/select/main.cc) | `CoSelect` 多通道 `CaseRead` 与超时 `CaseTimeout` |
| 协程锁与条件变量 | `comutex` / `cocond` · [comutex](examples/comutex/main.cc) · [cocond](examples/cocond/main.cc) | `CoMutex` / `CoRWMutex` 读写隔离、`CoCond` 通知唤醒 |
| 固定并发与栈路由池 | `copool` · [examples/copool/main.cc](examples/copool/main.cc) | `CoPool` 并发限制、多规格 `StackRequest` 路由与 `Release()` |
| 事件等待与外部回调 | `waitfor` / `socketpair_adapter` · [waitfor](examples/waitfor/main.cc) · [adapter](examples/socketpair_adapter/main.cc) | 定时等待、fd 可读事件与第三方异步回调适配 |
| 网络与阻塞客户端 | `echo_server` / `co_with_hiredis` / `co_with_mysql` · [echoserver](examples/echoserver/server.cc) · [redis](examples/redis/main.cc) · [mysqlpp](examples/mysqlpp/main.cc) | TCP Echo、Hook 配合 `hiredis`（可选依赖）、主线程探针 `mysqlclient`（可选依赖） |

构建并运行任意示例（完整运行条件与预期输出见 [可运行示例说明](examples/README.md)）：

```bash
cmake -S . -B build/examples -G Ninja -DNEED_EXAMPLE=ON -DCMAKE_CXX_COMPILER_LAUNCHER=ccache
flock /tmp/bbt-build.lock cmake --build build/examples --target chan --parallel 2
./build/examples/bin/examples/chan
```

## 环境要求、安装与集成

- **环境要求**：Linux（主平台）或 Windows x64（MSVC）、C++17 编译器、CMake ≥ 3.16（Windows 指南中的完整 `ctest --test-dir` 命令要求 ≥ 3.20）、Ninja、Boost ≥ 1.90（需包含 `context` 组件）。Windows 构建与限制见 [Windows 平台支持指南](docs/guides/windows-support.md)。
- **安装到用户目录**（默认前缀 `~/.local`，可通过 `BBT_INSTALL_PREFIX` 覆盖）：

```bash
git clone --recurse-submodules https://github.com/yqm-307/bbtools-coroutine.git
cd bbtools-coroutine
flock /tmp/bbt-build.lock ./scripts/install/install.sh
```

卸载时使用同一前缀运行 `./scripts/install/uninstall.sh`。如果只是试用，直接按调用手册在源码树构建即可，无需安装。

- **接入下游工程**：仅需 `#include <bbt/coroutine/coroutine.hpp>`，链接 `bbt_coroutine` 与 `-pthread`（若安装到自定义前缀，编译/链接时附带 `-I$PREFIX/include -L$PREFIX/lib -Wl,-rpath,$PREFIX/lib`），并开启 `-Werror=return-type -Werror=unused-result` 以启用宏调用期诊断。

## 文档与示例

| 文档 | 内容 |
| --- | --- |
| [在线 API 文档（Doxygen）](https://yqm-307.github.io/bbtools-coroutine/) | 由 CI 自动发布的 HTML API 参考（另见 [AI 文档索引](https://yqm-307.github.io/bbtools-coroutine/ai/index.md)） |
| [调用手册与 API 参考](docs/guides/api-reference.md) | 完整入门、执行模型、接口签名、返回码与所有权约束 |
| [可运行示例](examples/README.md) | `Chan`、`CoSelect`、`CoMutex`、`CoPool`、TCP Echo、Redis 等示例 |
| [运行时术语表](docs/guides/glossary.md) | 执行域、调度器、挂起点等核心概念定义 |
| [Windows 平台支持指南](docs/guides/windows-support.md) | Windows x64（MSVC）工具链、构建命令、已验证矩阵与已知限制 |
| [栈预算工具](docs/guides/stack-budget.md) | 协程入口栈大小估算与静态检查说明 |

## 贡献与许可

- 参与本库开发、测试与提交流程请参考 [开发流程](docs/guides/development.md)。
- 本项目基于 [Apache License 2.0](LICENSE) 开源。
