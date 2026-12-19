# Plan：Windows 平台一等支持（Issue #488）

> 状态：阶段 1–4（PR #489 `90a597f`、PR #490 `84c3ac0`、PR #491 `fdd4a37`、PR #492 `eb07c00`）已合入 `main`，阶段 5 文档验收收尾中（待合入后交用户确认关闭 Issue #488）

## 一、背景与变更概述

### 1.1 背景与动因

仓库 `bbtools-coroutine` 目前定位为「仅面向 Linux」（见 `README.md:30` 与 `AGENTS.md`）。[Issue #488](https://github.com/yqm-307/bbtools-coroutine/issues/488) 要求将 Windows 纳入一等支持平台：在保留现有公开协程语义的前提下，完成调度器、有栈上下文切换、work stealing、定时器、等待/唤醒、取消、channel、同步原语及已支持的 I/O-wait 能力，并具备真实的 Windows CI 构建与测试闭环。

前置代码调研显示，本仓核心运行时其实已具备较好的可移植基础：`Context` 已基于 `boost::context::detail::fcontext_t`，`pollevent` 已从 libevent 切换为 `boost::asio`，内置无锁队列（`concurrentqueue.h` / `lightweightsemaphore.h`）也已包含 `_WIN32` / `_MSC_VER` 分支。真正的平台硬耦合集中在五个有限区域：编译器/属性宏与构建脚本、`bbt/core/thread/lock/`、栈分配与保护、线程退出 TLS 回收、`pollevent` / `CoPollEvent` 句柄与事件后端，以及 `Hook.hpp` 中混入的 POSIX `dlsym(RTLD_NEXT)` 系统调用劫持。

### 1.2 变更内容

- **新增**：Windows x64（MSVC 首选）平台后端与构建/CI 流水线，支持核心协程调度、栈管理、定时器、等待/唤醒、取消、channel、同步原语及显式 socket I/O-wait。
- **新增**：跨平台句柄与编译器/导出宏抽象层，隔离 OS 差异，避免在公开头文件中暴露 Linux-only 或 Windows-only 实现类型。
- **变更（BREAKING — 仅针对假设默认包含 POSIX syscall hook 的调用点）**：将可跨平台使用的协程调度睡眠/等待入口（如 `bbtco_sleep`）与 Linux 专属的 `dlsym(RTLD_NEXT)` 透明 POSIX syscall Hook 分离；Windows 默认不提供透明全局 Winsock Hook，Linux 既有 Hook 行为与测试保持不变。
- **变更**：将默认仅面向 Linux 的 CMake 编译选项、警告参数、库导出策略与测试注册改为按平台区分，并为 Windows CI 增加锁定版本 `Boost 1.90.0`（`context` 组件）构建与回归路径。
- **变更**：同步更新 `README.md`、`AGENTS.md`、平台支持文档与限制说明，使声明范围与 Windows 实测通过范围严格一致。

### 1.3 目标、非目标与影响范围

**目标：**
- 以 **Windows Server 2025（`windows-2025`）+ MSVC x64** 作为首个一等 Windows 支持目标，完成完整构建与核心测试套件验证。
- 保证全部非 Hook 核心能力（调度器、work stealing、有栈切换与栈保护、定时器、取消、wait/wake、`Chan`/`CoSelect`/`CoMutex`/`CoRWMutex`/`CoCond`/`CoSignal`/`CoPool`）以及显式 socket I/O-wait 与 Linux 保持语义一致。
- 保持 Linux 现有构建、测试、Hook 与性能基线零回归。

**非目标：**
- 首期不做 Windows 透明全局 Winsock / CRT API Hook（不引入 Detours / MinHook 等运行时劫持）。
- 首期不将 MinGW-w64 或 Windows ARM64 纳入必过门禁（`clang-cl` 作为后续可选验证矩阵，不阻塞首期交付）。
- 首期不承诺 Windows 上对非 socket 通用文件句柄（普通磁盘文件、匿名管道等）提供与 Linux `fd` 完全等价的异步 I/O-wait；仅承诺已实测并通过测试的 socket / timer 路径（并在文档中明确边界）。
- 不修改 `docs/architecture/core-runtime-contract.md` 既有核心语义契约，也不改动 `bbt-framework` / `infra` 等外部仓库。

**影响范围：**
- `CMakeLists.txt`、`tests/CMakeLists.txt`、`.github/workflows/windows-smoke.yml`（后续阶段 4 视需要并入 `.github/workflows/ci.yml`）及新增 Windows Boost 构建脚本。
- `bbt/core/`（`Define.hpp`、`Attribute.hpp`、`thread/lock/`）。
- `bbt/pollevent/`（`detail/Define.hpp`、`Event.*`、`EventLoop.*`、`EvThread.*`）。
- `bbt/coroutine/`（`coroutine.hpp`、`detail/Context.cc`、`detail/Stack.cc`、`detail/StackPoolAllocation.cc`、`detail/CoPollEvent.*`、`detail/Hook.*`、`stats/RuntimeStats.cc`、`sync/CoWaiter.cc`、`runtime/RuntimeMain.cc`、`syntax/SyntaxMacro.hpp`）。
- `README.md`、`AGENTS.md`、Windows 支持与限制文档。

---

## 二、需求与验收场景

### 新增需求

#### 需求 1：受支持的 Windows 工具链可完整构建核心库与测试
库及测试套件必须在受支持的 Windows x64（MSVC）工具链与锁定版本 Boost（1.90.0 `context`）下完成配置、编译和链接，且不得依赖未声明的 POSIX 头文件或 GCC 专属语法扩展。

##### 场景：干净 Windows 环境构建
- **前提（GIVEN）**：Windows Server 2025 x64 环境已安装 MSVC 工具链、CMake 及锁定版 Boost 1.90.0（仅编译 `context` 组件）
- **当（WHEN）**：按文档命令配置并构建 `bbt_coroutine` 及测试目标
- **则（THEN）**：配置与构建均成功退出（退出码 0），产物可正常加载并启动测试进程

##### 场景：跨 DLL / 静态链接边界符号可见
- **当（WHEN）**：外部测试或示例可执行文件链接 Windows 产物并调用公开运行时、调度器与同步原语接口
- **则（THEN）**：无未解析外部符号，无跨模块 TLS 或全局单例重复实例化导致的崩溃

#### 需求 2：核心协程语义在 Windows 与 Linux 保持一致
调度器、有栈上下文切换、栈保护页、work stealing、定时器、取消、等待/唤醒、channel、同步原语及协程池在 Windows 上必须通过与 Linux 相同的行为断言。

##### 场景：核心套件在 Windows 运行
- **当（WHEN）**：在 Windows 上执行 `core`、`coroutine`（非 Linux Hook 专测）及 `pollevent` 测试集
- **则（THEN）**：调度启动模式、多尺寸栈借还、异常收口、协程取消、等待登记失败回滚、channel/select、互斥锁/读写锁/条件变量/信号及协程池用例全部通过

##### 场景：协程栈越界保护页生效
- **当（WHEN）**：在启用栈保护的条件下分配并释放协程栈
- **则（THEN）**：页大小按操作系统实时查询，保护页成功设置为不可读写并在归还/销毁前恢复可读写状态，不出现内存泄漏或权限残留

#### 需求 3：Windows 提供显式 socket I/O-wait 与定时器等待能力
在 Windows 上，调用方必须能够通过统一的跨平台等待入口对已建立的 socket（含 64 位原生句柄）和定时器执行协程化等待、超时与取消，不发生句柄截断或跨线程误唤醒。

##### 场景：socket 读写就绪等待与超时取消
- **前提（GIVEN）**：一对通过 loopback 连接的本地 socket
- **当（WHEN）**：受管协程在 socket 上等待可读/可写事件，并在对端写入或超时/取消到达时恢复
- **则（THEN）**：等待在事件到达时及时唤醒；超时返回超时状态；取消后不再阻塞 worker 线程且不遗留悬挂回调

##### 场景：64 位原生句柄不截断
- **当（WHEN）**：Windows 平台返回超过 32 位 `int` 表达范围的有效 socket 句柄值
- **则（THEN）**：句柄在事件注册、查表、关闭与回收全链路保持完整位宽，不被截断或误判为无效句柄

#### 需求 4：公开接口不暴露操作系统专属实现类型
被 Windows 与 Linux 共同使用的公开头文件不得泄漏 Linux-only 或 Windows-only 的底层句柄、锁、属性或系统调用拦截类型。

##### 场景：用户仅包含通用入口在 Windows 编译
- **当（WHEN）**：Windows 调用方仅包含 `<bbt/coroutine/coroutine.hpp>` 并编译使用调度器、睡眠、同步原语与协程池的代码
- **则（THEN）**：不引入 `<unistd.h>`、`<sys/cdefs.h>`、`<pthread.h>`、`<dlfcn.h>` 等 POSIX 头文件，也不向全局命名空间泄露 `windows.h` 宏污染（如 `min`/`max`）

#### 需求 5：CI 覆盖真实 Windows 构建与测试且文档与实测对齐
仓库 CI 必须包含真实运行的 Windows 构建与测试任务，文档必须准确记录受支持的工具链、架构、已验证功能集及明确不支持的限制（包括透明 Winsock Hook 与非 socket 通用句柄）。

##### 场景：PR 与 main CI 执行双平台校验
- **当（WHEN）**：涉及代码、CMake 或平台后端的变更触发 CI
- **则（THEN）**：除既有 Linux required checks 外，Windows CI 实际拉取/复用锁定版 Boost 1.90.0、完成构建并运行 Windows 测试矩阵，失败时如实阻断或告警（按门禁配置）

### 变更需求

#### 需求 6：可跨平台协程睡眠入口与 POSIX syscall Hook 解耦
协程调度层提供的休眠能力（`bbtco_sleep`）必须能够在不依赖 `dlsym(RTLD_NEXT)` 或透明 POSIX syscall 劫持的平台上正常工作；透明 POSIX syscall Hook 仅在 Linux 平台启用。

##### 场景：Windows 调用 `bbtco_sleep`
- **当（WHEN）**：受管协程在 Windows 上调用 `bbtco_sleep(ms)`（含 `ms > 0`、`ms <= 0` 与已取消态）
- **则（THEN）**：`ms > 0` 时协程让出当前 worker 并在定时到期后恢复；`ms <= 0` 与已取消态行为与 Linux 既有契约一致

##### 场景：Linux 透明 Hook 不回归
- **当（WHEN）**：在 Linux 上运行全部既有 `Test_hook*` 与 `Test_dns_lifecycle` 测试
- **则（THEN）**：行为与改动前完全一致，所有断言通过

#### 需求 7：Linux 现有构建、测试与契约不回归
引入平台抽象与 Windows 后端不得破坏 Linux 既有的编译选项、静态安全检查、格式检查、单元/集成测试与性能基线。

##### 场景：Linux 全量验证
- **当（WHEN）**：按仓库既有命令执行 Linux 构建、`smoke` 与相关 `focused` 测试集
- **则（THEN）**：全部通过，且无新增告警或安全检查违规

---

## 三、现状调研与技术设计

### 3.1 现状调研与约束

基于当前工作区源码实扫（2026-12-19），现有平台耦合点如下：

```text
+-----------------------------------------------------------------------+
|  Public API: bbt/coroutine/coroutine.hpp                              |
|  - 直接 #include detail/Hook.hpp (含 POSIX extern "C" 与 dlsym)       |
|  - bbtco_sleep(ms) 宏当前展开为 bbt::co::detail::Hook_Sleep(ms)        |
+-----------------------------------------------------------------------+
          |                         |                        |
          v                         v                        v
+-------------------+   +-----------------------+   +-------------------+
| bbt/core/         |   | bbt/pollevent/        |   | bbt/coroutine/    |
| - Define.hpp:     |   | - detail/Define.hpp:  |   | - Context.cc:     |
|   #include        |   |   #include<sys/time.h>|   |   GNU 初始化语法   |
|   <unistd.h>,     |   |   evutil_socket_t=int |   | - Stack.cc:       |
|   __builtin_expect|   | - Event.{hpp,cc}:     |   |   sysconf/mprotect|
|   __cplusplus 校验 |   |   posix::             |   |   /memalign       |
| - Attribute.hpp:  |   |   stream_descriptor   |   | - CoPollEvent.cc: |
|   <sys/cdefs.h>   |   |   + ::dup(fd)         |   |   SYS_nanosleep   |
|   __glibc_has_*   |   | - EvThread/EventLoop: |   | - RuntimeStats.cc:|
| - thread/lock/*:  |   |   参数用              |   |   pthread_key_t + |
|   pthread_mutex_t |   |   evutil_socket_t     |   |   initial-exec    |
|   (RECURSIVE),    |   +-----------------------+   | - CoWaiter.cc /   |
|   pthread_cond_t, |                               |   RuntimeMain.cc /|
|   pthread_spin_*  |                               |   StackPoolAlloc*:|
+-------------------+                               |   多余/待核 unistd |
                                                    +-------------------+
```

逐项关键事实（均已核对源码行号）：
1. **构建与依赖**：`CMakeLists.txt` 要求 `Boost 1.90 REQUIRED COMPONENTS context`，默认 `add_library(bbt_coroutine SHARED ${SRCS})`，无符号导出宏；硬编码 GCC flags（`-Wduplicated-branches`、`-Wduplicated-cond`、`-fPIC`、`-Werror=return-type` 等）。`scripts/ci/prepare_boost.sh` 锁定 Boost `1.90.0` SHA256 `5e93d582aff26868d581a52ae78c7d8edf3f3064742c6e77901a1f18a437eea9` 且只编译 `context`。
2. **Core 层**：
   - `bbt/core/Define.hpp:12` 无条件 `#include <unistd.h>`；第 29–34 行直接使用 `__builtin_expect`；第 89 行校验 `__cplusplus`（MSVC 须加 `/Zc:__cplusplus` 否则为 `199711L`）。
   - `bbt/core/Attribute.hpp:6` 无条件 `#include <sys/cdefs.h>`，且用 `__glibc_has_attribute(...)`，非 glibc 直接 `#error`。
   - `bbt/core/thread/lock/Mutex.*` 为**递归锁**（`PTHREAD_MUTEX_RECURSIVE`），并暴露 `pthread_mutex_t& getlock()` 供 `CountDownLatch.cc` 调用 `pthread_cond_wait` / `pthread_cond_timedwait`（另调 `clock_gettime(CLOCK_REALTIME, ...)`）；`Spinlock.*` 使用 `pthread_spinlock_t`。
   - `bbt/core/clock/`、`bbt/core/log/`、`bbt/core/errcode/`、`bbt/core/util/` 未发现额外 POSIX 强依赖（仅 `snprintf`/`vsnprintf`）。
3. **Pollevent 层**：
   - `bbt/pollevent/detail/Define.hpp:8` 包含 `<sys/time.h>`；第 89 行 `typedef int evutil_socket_t;`（Windows `SOCKET` 为 64 位 `UINT_PTR`，不可用 `int`）。
   - `bbt/pollevent/Event.cc:87-96` 使用 `::dup(fd)` + `boost::asio::posix::stream_descriptor` 以规避 Linux `close+dup2` 同号复用导致的 `epoll_reactor` 误删问题；Windows 无 `posix::stream_descriptor` 也不存在 `::dup(SOCKET)`。
4. **Coroutine 层**：
   - `bbt/coroutine/detail/Context.cc:247,278` 含 GNU 指定初始化器 `transfer{fctx : nullptr, data : nullptr}`（非标准 C++17，MSVC 直接报错）；底层 `fcontext_t` 由 Boost.Context 提供，MSVC x64 使用 MASM64 (`ml64.exe`)，官方要求关闭 `/GL` 并建议 `/EHs`。
   - `bbt/coroutine/detail/Stack.cc:27-163` 使用 `sysconf(_SC_PAGESIZE)`、`memalign`、`mprotect`。
   - `bbt/coroutine/detail/CoPollEvent.cc:2-5,82` 包含 `<fcntl.h>`、`<unistd.h>`、`<sys/syscall.h>`，并用 `::syscall(SYS_nanosleep, ...)` 绕过 hook 睡眠。
   - `bbt/coroutine/stats/RuntimeStats.cc:10-115` 使用 `pthread_key_t` 线程退出回调；快路径 `initial-exec` 已由 `#if defined(__GNUC__) || defined(__clang__)` 保护（MSVC 已落到标准 `thread_local` 分支）。
   - `bbt/coroutine/coroutine.hpp:22` 无条件 `#include <bbt/coroutine/detail/Hook.hpp>`；全仓非 Hook 专测业务代码（如 `CoPool.cc:509`）仅使用 `bbtco_sleep`（当前绑定到 `Hook_Sleep`），不依赖 syscall 劫持。
   - `bbt/coroutine/sync/CoWaiter.cc`、`bbt/coroutine/runtime/RuntimeMain.cc`、`bbt/coroutine/detail/StackPoolAllocation.cc` 包含 `<unistd.h>`（部分含 `<fcntl.h>`）。
5. **测试集**：`tests/CMakeLists.txt` 共注册 72 个 `bbt_unit_test`，使用 `-fno-rtti` 和 GCC flags；`Test_event_constructor_rollback` 使用 ELF 专属 `-Wl,--export-dynamic`；Hook 专测为 `Test_hook`、`Test_hook_contract`、`Test_hook_blocking_fd`、`Test_hook_timeout_flags`、`Test_hook_error_matrix`、`Test_hook_fd_epoch`、`Test_hook_fd_epoch_multi` 及依赖 POSIX socket/dns 的 `Test_dns_lifecycle`（是否迁出需在实施时核对 `DnsResolver`）。
6. **现成利好**：`bbt/coroutine/utils/lockfree/concurrentqueue.h` 与 `lightweightsemaphore.h` 已原生支持 `_WIN32` / `_MSC_VER`（且注释提醒 MinGW winpthreads 存在 `thread_local` bug，进一步佐证不首选 MinGW）。

### 3.2 设计方案与关键取舍

| 决策维度 | 选定方案 | 备选方案与放弃原因 |
|---|---|---|
| **目标工具链与 CI** | **`windows-2025` + MSVC x64**（主门禁），锁定 Boost `1.90.0`（`context`，MASM64，禁用 `/GL`、开 `/EHs`） | **MinGW-w64**：winpthreads 有已知 TLS 缺陷，靠 POSIX 模拟层掩盖真实 Windows 问题；**`clang-cl`**：可作为后续第二验证矩阵，但 `b2` 配置更复杂，首期不并行维护 |
| **库构建形态（Windows）** | **首期默认在 Windows 构建静态库（`STATIC`），或通过 CMake option 支持并保留显式 `BBT_CO_API` 导出规划** | **首期强行维持无导出宏的 `SHARED` DLL**：易踩符号缺失与跨 DLL `thread_local`/全局单例陷阱；`CMAKE_WINDOWS_EXPORT_ALL_SYMBOLS` 对数据成员/模板/TLS 支持不可靠 |
| **I/O-wait 后端** | **保持 Boost.Asio 作为统一底层，在 `pollevent/Event` 内分平台后端**：Linux 继续 `posix::stream_descriptor` + `dup`；Windows 首期仅承诺 **socket 的 `EV_READ`/`EV_WRITE` 就绪等待 + `EV_TIMEOUT` 定时器**，通过 Asio `ip::tcp::socket::async_wait`（底层在 Windows 上内部走 `select_reactor` 回退，而非原生 IOCP readiness）适配，并把 `evutil_socket_t` 扩宽为 `intptr_t` 以容纳 64 位 `SOCKET` | **全局透明 Winsock Hook（Detours/MinHook）**：维护与兼容风险高、无法覆盖全部 POSIX fd 语义；**直接手写 `WSAPoll`/`select` 线程**：绕开既有 Asio `EventLoop` 与 timer 统一调度 |
| **Windows socket 生命周期与防复用** | Windows 下 `Event` 优先通过 `WSADuplicateSocketW` / `WSASocketW` 复制隔离内部 socket（若目标 socket 支持）**或**在无法复制时用内部 Generation/Epoch 守卫配合同步 cancel-before-close 约束，并在设计单测中覆盖关闭竞争 | 直接无保护 adopt 外部 `SOCKET`：外部 `closesocket` 后同值复用可能引发误 cancel 或竞态 |
| **Hook 与 `bbtco_sleep` 解耦** | 将 `bbtco_sleep`（及底层的协程定时器等待实现）移至跨平台头/源（如 `detail/CoSleep.*` 或 `CoPollEvent` 定时器入口），`Hook_Sleep` 仅作为 Linux 转发层；`Hook.hpp` 中 POSIX `dlsym` / `extern "C"` 部分仅在 `__linux__` 编译与包含 | 在 Windows 伪造全套 POSIX `Hook_*` stub：违背契约、增加死代码与误导性 API 面 |
| **平台锁与 TLS 后端** | `bbt/core/thread/lock/`：`Mutex` 保持递归锁语义（Linux `PTHREAD_MUTEX_RECURSIVE`，Windows `CRITICAL_SECTION` / `std::recursive_mutex`）；`CountDownLatch`（`Mutex::getlock()` 全仓仅它调用）改为内部独立 `std::mutex` + `std::condition_variable`（`wait_for` 为单调时钟，比 `CLOCK_REALTIME` 更稳，且避免 `SleepConditionVariableCS` 在递归持锁下死锁）；`Spinlock` 使用 `std::atomic_flag` + `YieldProcessor()`/`_mm_pause()`；`RuntimeStats.cc` 在 Windows 采用 `FlsAlloc`（`WINAPI` 回调，配合既有 immortal storage）替代 `pthread_key_t` | 用 `std::mutex` 替换 `Mutex`：会破坏原有**递归锁**语义；`CRITICAL_SECTION` 配 `SleepConditionVariableCS`：递归持锁超 1 层会死锁；直接依赖静态析构顺序：可能与退出期线程统计折叠竞态 |
| **原生 sleep 与栈保护** | `CoPollEvent.cc` 的原生防 hook 睡眠：Linux 保留 `::syscall(SYS_nanosleep, ...)`，Windows 使用 `std::this_thread::sleep_for`（无 hook 无需绕过）；`Stack.cc` 抽象页大小/对齐分配/保护页（Linux `sysconf`/`memalign`/`mprotect`，Windows `GetSystemInfo`/`VirtualAlloc`/`VirtualProtect` + `VirtualFree(MEM_RELEASE)`，注意 64 KiB 分配粒度） | 在 Windows 用 `_aligned_malloc` + `VirtualProtect`：可能与堆元数据共享物理页导致误伤，不如 `VirtualAlloc` / `VirtualFree` 安全隔离 |

> [!NOTE]
> **Windows `min`/`max` 与 `windows.h` 隔离原则**：所有 Win32 API（`<winsock2.h>`、`<windows.h>`）**只能**在 `.cc` 平台后端实现文件内包含，并统一定义 `WIN32_LEAN_AND_MEAN` 与 `NOMINMAX`；公开头文件中严禁出现 `<windows.h>` 或 `<winsock2.h>`。

> [!IMPORTANT]
> **关于 `bbt_coroutine` 库形态的审阅确认点**：若下游消费方强依赖 Windows `.dll` 动态库而非 `.lib` 静态库，需在阶段 1 前拍板并补充 `BBT_CO_API` 显式导入导出宏（将加大改动面）。本文默认方案按 **Windows 首期 `STATIC`（Linux 保持 `SHARED`）** 拆解任务。

### 3.3 改动边界（改什么 / 不动什么）

**拟新增：**
- `scripts/ci/prepare_boost.ps1`（Windows 按锁定 `1.90.0` SHA256 下载并构建 Boost.Context，支持源码缓存）。
- `.github/workflows/windows-smoke.yml`（独立 Windows x64 CI 冒烟 workflow，避免违反 `scripts/ci/test_formal_ci.py` 对 `ci.yml` 的 `ubuntu-24.04` 与 `result` 静态契约）。
- `docs/guides/windows-support.md`（受支持工具链、架构、构建命令、已验证功能表与已知限制）。
- 平台适配实现（尽量内聚在现有模块内，如 `bbt/pollevent/`、`bbt/core/thread/lock/`、`bbt/coroutine/detail/Stack.cc` 的 `#ifdef _WIN32` 分支或少量内部 `.cc` 文件；不新增顶层目录）。

**拟修改：**
- `CMakeLists.txt`、`tests/CMakeLists.txt`（MSVC flags、`/Zc:__cplusplus`、`/EHs`、关闭 `/GL`、Windows 下链接 `ws2_32` 且不链 `${CMAKE_DL_LIBS}`、按平台控制 `STATIC`/`SHARED` 与 Linux 专属测试/链接选项）。
- `bbt/core/Define.hpp`、`bbt/core/Attribute.hpp`（去除硬性 `<unistd.h>` / `<sys/cdefs.h>`，按编译器适配 branch hint 与属性宏）。
- `bbt/core/thread/lock/{ILock.hpp,Mutex.*,Spinlock.*,CountDownLatch.*}`（保留递归锁与限时等待语义，隔离 `pthread_*` 到 Linux 分支）。
- `bbt/pollevent/detail/Define.hpp`、`bbt/pollevent/{Event.*,EventLoop.*,EvThread.*}`（移除 `<sys/time.h>`、扩宽句柄类型、拆分 Windows Asio socket 后端）。
- `bbt/coroutine/detail/Context.cc`（修复 GNU 指定初始化器）、`Stack.cc` / `StackPoolAllocation.cc`（Windows `VirtualAlloc`/`VirtualProtect`）、`CoPollEvent.{hpp,cc}`（原生句柄类型对齐、`SYS_nanosleep` 分平台、移除多余 POSIX 头）。
- `bbt/coroutine/stats/RuntimeStats.cc`（Windows `FlsAlloc` + 移除 GCC 专属 `tls_model`）、`bbt/coroutine/sync/CoWaiter.cc` 与 `bbt/coroutine/runtime/RuntimeMain.cc`（清理/隔离 POSIX 头）。
- `bbt/coroutine/coroutine.hpp`、`bbt/coroutine/syntax/SyntaxMacro.hpp`、`bbt/coroutine/detail/Hook.{hpp,cc}`（解耦 `bbtco_sleep`，POSIX Hook 仅在 Linux 启用）。
- `.github/workflows/ci.yml`（阶段 4 视 required checks 策略评估是否并入及同步更新 `scripts/ci/test_formal_ci.py`）。
- `README.md`、`AGENTS.md`（同步平台支持边界与 Windows 说明链接）。

**明确保持原样不动：**
- `docs/architecture/core-runtime-contract.md` 的运行时语义契约（仅在发现实现冲突时记录，不默默改写）。
- 调度器 `Scheduler`、`Processer`、`CfsRunQueue` 及同步原语状态机（`Chan`、`CoSelect`、`CoMutex`、`CoRWMutex`、`CoCond`、`CoSignal`）核心算法。
- Linux 上 `Hook.hpp` / `Hook.cc` 的透明拦截语义、`StackBudgetDiagnostics`（仍 fail-closed 限定 Linux x86_64 + GNU）及 `NEED_VALGRIND`。
- `bbt/coroutine/utils/lockfree/*`（已有 `_WIN32` / `_MSC_VER` 支持）。
- 既有性能基准阈值、分支保护与 `third-party/bbtools-pub`。

### 3.4 风险、缓解与待定事项

- **[MSVC 与 Boost.Context 异常/ABI 不匹配导致崩溃]** -> 构建配置显式强制 `/EHs`、关闭 `/GL`、统一 `/MD`（或 `/MT` 与 Boost.Context 一致），并在阶段 1 尽早用异常跨协程切换测试验证。
- **[Windows `Event` 外部 `closesocket` 后句柄值复用引发误唤醒或竞态]** -> 优先验证 `WSADuplicateSocketW` 方案；对不可复制情形启用 epoch/generation 守卫并补充关闭竞争回归测试。
- **[`windows.h` / `winsock2.h` 宏污染（`min`/`max`、`ERROR`、`DELETE` 等）破坏业务代码]** -> 严格限制仅在 `.cc` 内部引入并加 `WIN32_LEAN_AND_MEAN` 与 `NOMINMAX`；公开头零 Windows 系统头。
- **[`tests/CMakeLists.txt` 中部分测试隐式依赖 POSIX `pipe()`/`socketpair()`/`fork()` 或 `-Wl,--export-dynamic`]** -> 在阶段 4 逐条盘点并分类：属于核心语义的改用跨平台 loopback socket 或标准线程；属于 Linux 专属机制的在 CMake 中显式标记跳过并在 `docs/guides/windows-support.md` 列明。
- **[`tests/` 文件普遍包含 `#define BOOST_TEST_DYN_LINK` 但内嵌 `boost/test/included/unit_test.hpp`]** -> MSVC 下可能触发 Boost auto-link 寻找 `boost_unit_test_framework*.lib`；在 Windows 编译选项中定义 `BOOST_ALL_NO_LIB` 规避。
- **[Windows hosted runner 构建 Boost 1.90.0 耗时偏长]** -> 在 `prepare_boost.ps1` 与 CI 中按锁定版本 + SHA256 校验缓存原始归档（与 Linux `ci.yml` 同一安全模型），并仅编 `context` 组件。

---

## 四、分步实施任务

### 1. 基础可移植性与 Windows 构建骨架

- [x] 1.1 在 `bbt/core/Define.hpp` 与 `bbt/core/Attribute.hpp` 移除无条件的 `<unistd.h>` / `<sys/cdefs.h>`，为 MSVC/GCC/Clang 提供等价的 `bbt_likely`、`bbt_unlikely` 与 `BBTATTR_*` 宏（Linux GCC 已通过编译与测试，MSVC 待 Windows 冒烟 CI 实跑确认）。
- [x] 1.2 在 `bbt/coroutine/detail/Context.cc` 将 GNU 指定初始化器（`{fctx : nullptr, data : nullptr}`）改为标准 C++17 初始化，并核查清理 `bbt/coroutine/sync/CoWaiter.cc`、`bbt/coroutine/runtime/RuntimeMain.cc` 与 `bbt/coroutine/detail/StackPoolAllocation.cc` 中多余的 POSIX 头文件。
- [x] 1.3 更新 `CMakeLists.txt` 区分 MSVC 与 GNU/Clang 编译选项（MSVC 启用 `/Zc:__cplusplus`、`/EHs`、关闭 `/GL`、Windows 默认 `STATIC` 并链接 `ws2_32`、不链 `${CMAKE_DL_LIBS}`），Linux 配置/构建与 10/10 冒烟已通过。
- [x] 1.4 新增 `scripts/ci/prepare_boost.ps1`（锁定 Boost `1.90.0` 与 SHA256 `5e93d582aff26868d581a52ae78c7d8edf3f3064742c6e77901a1f18a437eea9`，仅编 `context` 组件，启用 `address-model=64` 与 `/EHs /GL-`，默认 `variant=release,debug`）。
- [x] 1.5 新增 `.github/workflows/windows-smoke.yml` 作为独立 Windows x64 冒烟 CI（`windows-2025` + MSVC x64 + `prepare_boost.ps1` 归档缓存 + `cmake` Boost 探测 + 实编实跑 `core/lock` `Test_countdown_latch` + 最小 `Boost.Context` `fcontext` 切换冒烟），PR #489 实跑绿灯并已合入 `main`（`90a597f`）。

### 2. Core 锁原语、栈内存保护与 TLS 退出回调

- [x] 2.1 为 `bbt/core/thread/lock/{ILock.hpp,Mutex.*,Spinlock.*,CountDownLatch.*}` 实现跨平台/Windows 后端（`Mutex` 用 `std::recursive_mutex` 保持递归语义，`Spinlock` 用 `std::atomic_flag` + `_mm_pause()`，`CountDownLatch` 统一为 `std::mutex` + `std::condition_variable`）；Linux 与 Windows 冒烟 CI 均已通过（PR #489）。
- [x] 2.2 移除 `bbt/coroutine/detail/Stack.hpp` 中的 `<sys/mman.h>`，为 `bbt/coroutine/detail/Stack.cc` 增加 Windows 分支（`GetSystemInfo` 查询页大小、`VirtualAlloc` 分配页对齐内存、`VirtualProtect` 设置/恢复 `PAGE_NOACCESS` 保护页、`VirtualFree(MEM_RELEASE)` 失败即 `std::terminate()`，错误码走 `std::system_category()`），并在 `windows-smoke.yml` 新增直接编译真实 `Stack.cc` 的 SEH `EXCEPTION_ACCESS_VIOLATION` 与注入负例冒烟（PR #490 已合入 `main`，`84c3ac0`）。
- [x] 2.3 为 `bbt/coroutine/stats/RuntimeStats.cc` 实现 Windows `FlsAlloc` / `FlsGetValue` / `FlsSetValue` 线程退出折叠后端（`WINAPI` 回调复用 `FoldShardOnExit`）；代码与 Linux `coroutine.runtime_base_stats` 已在 PR #490 合入，Windows `/c` 编译探针已在阶段 3（PR #491）通过，运行态 `coroutine.runtime_base_stats` 已在阶段 4（PR #492，run `50516266897`）通过。

### 3. 解耦 `bbtco_sleep` 与跨平台 Pollevent / I/O-wait 后端

- [x] 3.1 将 `bbtco_sleep` 底层实现从 `Hook_Sleep` 拆分为跨平台 `CoSleepMs`（保留 `Hook_Sleep` 在 Linux 上转发且语义不变），更新 `bbt/coroutine/syntax/SyntaxMacro.hpp` 与 `bbt/coroutine/coroutine.hpp`，移除 `CoPool.cc` 无用 `Hook.hpp` 引用，并在 Windows CMake `SRCS` 中排除 `Hook.cc`（PR #491 已合入 `main`，`fdd4a37`）。
- [x] 3.2 在 `bbt/pollevent/detail/Define.hpp` 移除无条件 `<sys/time.h>` 并把 `evutil_socket_t` 扩宽为 Windows `intptr_t`，同步更新 `Event.*`、`EventLoop.*`、`EventBase.*` 与 `CoPoller::CreateEvent` 签名（上层协程 FD 等待链的 64 位句柄扩宽已在阶段 4 PR #492 完成）。
- [x] 3.3 在 `bbt/pollevent/Event.{hpp,cc}` 实现 Windows socket 等待后端（基于 `WSADuplicateSocketW` / `WSASocketW` 复制隔离 + `WSAPoll` 就绪等待器，严格校验 `AF_INET`/`AF_INET6` 与 TCP/UDP 协议，避免把用户 socket 绑定到内核 IOCP 导致重复 `CreateEvent` 或跨 `EventLoop` 等待报 `ERROR_INVALID_PARAMETER`；不改动用户 socket 阻塞模式，单所有权管理 `dup_sock`，同轮 fd/timer 锁内完成仲裁，本仓公共头不直接包含 Win32 系统头并在 `EventBase.hpp` / `ICoroutine.hpp` 暂用 `#undef CreateEvent` / `#undef Yield` 避开 Win32 宏冲突），并在 `bbt/coroutine/detail/CoPollEvent.cc` 将 `SYS_nanosleep` 保护在非 Windows 分支、Windows 使用 `std::this_thread::sleep_for`。
- [x] 3.4 阶段 3 `windows-smoke.yml`（PR #491，run `50486470698`）通过 `RuntimeStats.cc` / `CoPollEvent.cc` / `CoPoller.cc` 的 MSVC `/c` 编译探针与 `pollevent_win_smoke.exe`；阶段 4（PR #492，run `50516266897`）在 Windows `ctest` 通过 `coroutine.eventloop_backend`、`coroutine.copoller_deferred_owner`、`coroutine.io_executor` 等跨平台用例（Linux 专属 `Test_poller`、`Test_eventloop`、`Test_eventloop_boundary`、`Test_eventloop_contract` 边界见 `docs/guides/windows-support.md`）。

### 4. Windows 测试矩阵适配与 CI 闭环

- [x] 4.1 更新 `tests/CMakeLists.txt`：按平台控制 `-fno-rtti`/告警标志与 `-Wl,--export-dynamic`，在 MSVC 下定义 `BOOST_ALL_NO_LIB`；明确分类 Linux 专属测试（`if(CMAKE_SYSTEM_NAME STREQUAL "Linux")`）与跨平台核心测试；扩宽上层 FD 等待链 64 位句柄，启用 MSVC `/GT` 与值语义 TLS 访问器，设置 Windows 默认栈 `64 KiB`，并修复 `Test_chan.cc` / `Test_co_rwmutex.cc` `/DNDEBUG` 断言与 `Test_reliability.cc` `DL-01` 栈 UAF（PR #492，`eb07c00`）。
- [x] 4.2 将 `.github/workflows/windows-smoke.yml` 升级为完整 Windows x64 `cmake` + `ctest` 跨平台矩阵（保持 `.github/workflows/ci.yml` 的 `ubuntu-24.04` / `result` 静态契约不变）；run `50516266897` 实测 `100% tests passed out of 88`（`70.28s`，含 `coroutine.reliability` `17.21s`）。
- [x] 4.3 运行 Linux 既有全量验证（`CI` run `50516266866`：`文档检查`、`变更类型检测`、`编译 & 单元测试`、`性能回归检查`、`result` 5/5 绿灯）。

### 5. 文档对齐与整体验收

- [x] 5.1 新增 `docs/guides/windows-support.md` 记录受支持工具链（`windows-2025` Visual Studio 18 / MSVC 工具集 `14.52.37025`、`cl 19.52.37032.0` 与本地 VS 2022 `19.44`）、Boost `1.90.0` 要求、构建与测试命令（注明 CMake/CTest ≥ 3.20）、已验证功能清单、默认值差异与已知限制，并更新 `README.md` 与 `AGENTS.md` 中的平台边界声明。
- [ ] 5.2 对照第二章需求 1–7 核对 PR #489–#492 的 Windows CI / Linux CI 证据及本阶段文档 PR 门禁，合入后汇报完整验收结论，**保留 Issue #488 待用户确认关闭**。
