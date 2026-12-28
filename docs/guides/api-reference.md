# bbtools-coroutine 调用手册与 API 参考

这是给应用开发者和编码 Agent 的入口。先跑通下面的程序，再按需求查本页：**配置启动 → 提交任务 → 用通道或等待原语收齐结果 → 返回退出码**。本库只提供 Linux 上的有栈协程、调度、同步和 Hook I/O，不提供网络协议、分布式服务或业务停机流程。签名与失败行为以头文件和测试体现的当前行为为准；文档与之冲突时修正文档。

## 第一个可执行程序

依赖：Linux、C++17、Boost ≥ 1.90（含 `context`）、CMake、Ninja；以下构建命令使用 ccache。无需安装到系统目录。在仓库根目录执行 `mkdir -p build`，把下面代码保存为 `build/app.cc`：

```cpp
#include <cstdio>
#include <bbt/coroutine/coroutine.hpp>

int bbtco_main()
{
    auto result = bbt::co::sync::Chan<int, 1>::Create();
    bbtco [result] { (void)result->Write(42); };
    int value = 0;
    if (result->Read(value) != 0)
        return 1;
    std::printf("result: %d\n", value);
    return 0;
}

BBTCO_MAIN()
```

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER_LAUNCHER=ccache
flock /tmp/bbt-build.lock cmake --build build --target bbt_coroutine --parallel 2
c++ -std=c++17 -Werror=return-type -Werror=unused-result -I. build/app.cc -Lbuild/lib \
    -Wl,-rpath,"$PWD/build/lib" -lbbt_coroutine -pthread -o build/app
./build/app
```

预期输出 `result: 42`，退出码 `0`。接入其他工程时，编译器需要能找到 `<bbt/coroutine/coroutine.hpp>`，链接 `bbt_coroutine`。若使用 `scripts/install/install.sh`，头文件和库分别安装到 `$BBT_INSTALL_PREFIX/include`、`$BBT_INSTALL_PREFIX/lib`（前缀默认 `~/.local`）；下游使用 async 宏时也开启上述两项诊断。

> **迁移说明（命名空间与统一工厂）：**
> - 对外命名空间已从 `bbt::coroutine` 统一为 `bbt::co`（不再保留 `bbt::coroutine` 别名），`#include <bbt/coroutine/...>` 头文件路径保持不变；
> - 移除 `bbtco_make_*` 宏、自由函数 `Chan<T, N>()`，以及通用作用域退出回调语法（常规 C++ 清理统一使用 RAII 类型）；同步与池改用 `sync::<Type>::Create()`（如 `sync::Chan<int, 1>::Create()`、`sync::CoMutex::Create()`、`sync::CoSignal::Create()`）与 `pool::CoPool::Create(...)`；
> - 命名空间变更为外部链接符号带来不兼容 ABI 变化，依赖方升级后须全量重编译，不得混用旧版二进制产物。

## 调用方看到的架构

```mermaid
flowchart LR
    App[应用] --> Entry[BBTCO_MAIN / RuntimeMain]
    Entry -->|启动并提交主任务| Scheduler[Scheduler 调度器]
    Scheduler --> Workers[Processer 工作线程]
    Workers -->|运行或恢复| Co[受管协程]
    Co --> Sync[Chan / 锁 / CoPool]
    Co --> IO[Hook I/O / 定时等待]
    IO --> Poller[CoPoller / EventLoop]
    Poller -->|就绪后唤醒等待者| Scheduler
```

运行时已启动描述**进程**；能否调用 `bbtco_sleep` 等挂起原语 取决于**当前是否在受管协程中**。工作线程一次执行一个协程，挂起后可换工作线程恢复。不要带着线程局部状态或原生线程锁跨挂起点，不要在协程中阻塞等待 `future::get()` 或 `join()`。[术语表](glossary.md)给出中英对照及内部回调的例外。

## 启动与结果交付时序

下面是正常返回的一条可能时序；写者也可以先于读者运行。缓冲通道保存早到的值，不依赖执行先后。

```mermaid
sequenceDiagram
    participant N as 原生主线程
    participant R as 运行时
    participant M as 主协程 bbtco_main
    participant T as 子协程
    participant C as 结果通道
    N->>R: BBTCO_MAIN 进入，启动调度器
    opt 使用 WITH_HOOK 入口
        R->>N: 在原生主线程执行提交前回调，不能挂起
        N-->>R: 返回 0，允许提交主任务
    end
    R->>M: 提交并调度主协程
    M->>R: bbtco 注册子协程
    M->>C: Read，空时挂起主协程
    R->>T: 调度子协程
    T->>C: Write 交付结果
    C-->>M: Read 取得结果
    M-->>R: 返回退出码
    R-->>N: 原生 main 返回
```

`bbtco` 创建的任务是 **detached**：注册成功不等于完成，`yield` 和定时睡眠都不是完成通知。像上例一样按值捕获共享句柄，在主任务返回前收齐所有必要结果（包括失败）；运行时没有业务 `Stop()`，不会替应用排空子任务。子任务未捕获的异常也不会沿注册者的调用栈返回。

## 按任务选接口

| 想做什么 | 从哪里开始 | 别踩这个坑 |
| --- | --- | --- |
| 启动应用、配置 worker 或栈 | 默认 `BBTCO_MAIN()`；选项用 `BBTCO_MAIN_WITH_OPTIONS(expr)`；完整配置在 `BBTCO_MAIN_WITH_SETUP()` 的 `setup_runtime()` 中设置 | 一个可执行只定义一次入口；不要在 `bbtco_main` 里再 `Start()` |
| 启动前后接宿主代码 | `BBTCO_MAIN_WITH_HOOK()` 在启动后、提交前调用 `int bbtco_main_thread_hook()`；提交后宿主入口用 `BBTCO_MAIN_WITH_SETUP_AND_HOST_HOOK()` | 提交前回调返回非零不提交；提交后 host hook 与主协程并发，运行时等二者都结束 |
| 创建任务、等待 async 结果 | [注册与调用语法](#2-协程注册与调用语法)；[让出、睡眠与查询](#3-让出睡眠查询) | 顺序 async 在调用时开始；只有绑定的操作才推迟执行 |
| 传值、等完成、从多路取一条 | [Chan](#4-chan)、[CoSelect](#5-coselect) | 通道关闭后用 `Read` 排空；select 命中不一定取得了值 |
| 保护共享状态、通知等待者 | [锁与 RAII](#6-comutex--读写锁--raii)、[CoCond](#7-cocond) | `CoCond` 不保存早到通知，也不代你释放业务锁 |
| 限制任务并发 | [CoPool](#8-copool) | 用通道收齐结果，再由池外调用 `Release()`；队列中未开始的任务会被丢弃 |
| 等 fd 或定时器、使用阻塞式客户端 | [事件等待](#9-事件等待)、[Hook / I/O](#10-hook--io) | Hook 不保证第三方库线程安全；同一连接的读写和关闭要有明确的所有者 |
| 使用特定栈、共享 executor 或对象观测 | [配置](#11-配置)、[共享 executor](#12-io-共享-executor)、[对象身份与观测](#13-对象身份与创建观测) | 协程创建后不扩栈；`Close()` 不等于对象已析构 |
| 读取运行时基础统计 | [基础统计](#14-运行时基础统计) | 累计计数不因读取或排空而清零；并发快照不作为排空收据 |

时间未另写时为毫秒。返回码以各接口表为准；尤其不要将 `1`（超时）或 `CoSelect::Run()` 的分支下标当成通用成功码。下文同时列出供框架集成的调度器和 driver 接口，不是常规应用必须走的步骤。想运行完整场景时查[示例目录](../../examples/README.md)。

## 1. 运行时入口

### 应用入口和配置

每个应用定义 `int bbtco_main()`（需透传命令行参数时定义 `int bbtco_main(int argc, char* argv[])` 并使用 `BBTCO_MAIN_WITH_*ARGS*`；运行时仅借用 `argc/argv`，不复制数组或字符串，勿将借用带入 detached 任务）。`BBTCO_MAIN_WITH_OPTIONS(expr)` 在启动前取一次 `bbt::co::RuntimeOptions` 值：`initial_workers`、`default_stack`（`StackRequest{usable_bytes, protect}`）和 `stacks` 可选；不用的字段保持默认。完整配置在 `void setup_runtime()` 中设置，返回后冻结，不是运行期调参入口。

`BBTCO_MAIN_WITH_SETUP_AND_HOST_HOOK()` 需要 `void setup_runtime()` 和 `int bbtco_main_host_hook(bbt::co::HostHookContext&)`。host hook 在原生主线程运行，可阻塞但不可使用协程等待原语；不能假定主任务已经就绪。需要主任务完成通知时用 `OnMainTaskDone(callback)`；回调可能在主协程上执行，也可能由登记线程立即执行。回调必须不受执行域限制，不能捕获 `CoRuntimeOnly` 对象、抛异常、阻塞或借用可能失效的栈变量。

以下 `Scheduler` 接口供接入自有运行循环或测试；常规应用不需要手动调用 `Start()` 或 `LoopOnce()`。

### `g_scheduler`

- 头文件：`bbt/coroutine/detail/Define.hpp`、`bbt/coroutine/detail/Scheduler.hpp`
- 签名：`#define g_scheduler (bbt::co::detail::Scheduler::GetInstance())`
- 说明：全局单例。`GetInstance()` 返回 `std::unique_ptr<Scheduler>&`。

### `Scheduler::Start`

- 头文件：`Scheduler.hpp`
- 签名：`void Start(SchedulerStartOpt opt = SCHE_START_OPT_SCHE_THREAD);`
- 前置：一次性启动。成功初始化后重复 `Start`（含并发 `Start`）抛 `std::logic_error`，不重置配置/队列、不新增 worker；`THREAD` 模式 assert `m_sche_thread == nullptr`。
- 选项（`Define.hpp`）：

| 值 | 行为 |
|----|------|
| `SCHE_START_OPT_SCHE_THREAD`（默认） | 后台调度线程，`Start` 在 worker 创建后返回 |
| `SCHE_START_OPT_SCHE_LOOP` | 当前线程阻塞跑调度循环 |
| `SCHE_START_OPT_SCHE_NO_LOOP` | 只创建 worker，由调用方 `LoopOnce` 驱动 |

### `Scheduler::LoopOnce`

- 签名：`void LoopOnce();`
- 前置：仅 `NO_LOOP`。已 `Start(THREAD)` 时 assert。

### `Scheduler::IsInitialized`

- 签名：`bool IsInitialized() const noexcept;`
- 说明：运行时是否已完成必要初始化；不表示当前在受管协程中。初始化标志在进入运行循环前发布，完成后恒为 true——没有停机状态，因此不会因业务关闭归零。

运行时随进程存活，没有 `Scheduler::Stop()`；worker 缩容不等于关闭运行时。

### Processer 扩缩容控制与查询

头文件：`bbt/coroutine/detail/Scheduler.hpp`；结果及状态类型位于 `Define.hpp`，命名空间均为 `bbt::co::detail`。

| 签名 | 行为 |
|---|---|
| `ProcesserResizeResult SetProcesserNum(size_t num)` | 请求 `[min,max]` 内的活动 worker 数；合法请求（含 same-target）切到 Manual、重置采样；扩容整批发布，缩容协作退役 |
| `ProcesserResizeResult SetProcesserAutoScale(bool enable)` | 显式切换 Auto/Manual 并重置双向采样；不通过并发修改配置字段切换 |
| `size_t GetProcesserNum()` | 当前 active 数，已经扣除 Retiring/Exited，不是物理线程总数；未初始化返回 0 |
| `size_t GetProcesserTargetNum()` | 最近提交的目标数，未初始化为 0 |
| `size_t GetProcesserRetiringNum()` | 已移出 active、尚未发布 Exited 的 worker 数；未初始化返回 0 |
| `size_t GetProcesserExitedUnjoinedNum()` | 已发布 Exited、尚未完成 join 的 worker 数，包含等待 TLS 析构的线程；未初始化返回 0 |
| `ProcesserScalingMode GetProcesserScalingMode()` | 当前 Manual/Auto，未初始化为 Manual |

- `ProcesserLifecycleState{Preparing, Active, Retiring, Exited, Joined}` 区分线程生命周期；不改既有 `ProcesserStatus` 数值或 driver 的结果集合。各 getter 单独同步，不构成同一时刻的联合快照。
- `ProcesserResizeResult`：`Ok` 为扩容/同目标请求已提交；`Pending` 为缩容目标已提交，但退役/物理回收尚未完成；`NotInitialized` / `InvalidTarget` / `DriverBound` / `CreateFailed` / `SelfRetire` / `Busy` 为未接受该目标。拒绝的手动请求不改变 target/mode/采样。扩容准备分配或线程初始化失败返回 `CreateFailed`，不公开半批；缩容准备分配失败或未完成退役总数将超过 32 时返回 `Busy`。
- Bound/Failed/Detaching driver 均 pin 所属 worker，目标低于可保留数量时返回 `DriverBound`。在 worker 上调用时会跳过自身；若必须退役自身才能达到目标，返回 `SelfRetire`，不等待自身。控制可能持锁、创建线程并等待初始化，不是无阻塞接口，建议由外部控制线程调用。
- `Ok`、`Pending`、active 下降及 `PROC_EXIT` 都不是物理 join 收据；观察 retiring 与 exited-unjoined 均归零才能确认已提交退役记录收口。用户 TLS 析构未完成时保持 exited-unjoined，reaper 不为等待它阻塞调度事件驱动。
- THREAD/LOOP 的调度循环推进 auto 与 reaper；NO_LOOP 无隐藏调度线程，auto 采样依赖 `LoopOnce()`，`SetProcesserNum()` 与 `LoopOnce()` 均能推进 reaper。getter 不推进回收；停止调用控制/驱动入口时可能保持 exited-unjoined。单次收割至多 8 条已完成线程退出的记录，不强杀用户代码，不展开 parked 栈。
- `Start` 在一次性启动状态和线程副作用前消费 `ResolveProcesserScalingBounds`；非法配置抛 `std::invalid_argument`，修正后可重试。具体配置见本文配置表，运行时语义见契约 §6.1–§6.3。
- 解析后 `min < max` 时，空闲 active worker 可立即偷取其它 active worker 的本地积压，不等待当前 Resume 超过停顿阈值；手动扩容同样可分担连续短任务。`min == max` 的固定规模保留原偷取阈值。两者都不抢占正在 Resume 的协程，也不保证定向首投的硬亲和。

### `Scheduler::RegistCoroutineTask`

- 签名：
  - `void RegistCoroutineTask(const CoroutineCallback& handle, const char* desc = nullptr);`
  - `void RegistCoroutineTask(const CoroutineCallback& handle, bool& succ) noexcept;`
  - `void RegistCoroutineTask(size_t stack_size, const CoroutineCallback& handle, const char* desc = nullptr);`
  - `void RegistCoroutineTask(size_t stack_size, const CoroutineCallback& handle, bool& succ) noexcept;`
- 前置：运行时已初始化。超过 `m_cfg_max_coroutine` 会抛异常。
- `desc`：写入协程，诊断可读回。空表示未命名。
- 栈大小：带 `stack_size` 的两个重载表示「本协程可用的字节数」，按实测系统页向上对齐后生效（`GetLocalCoroutineStackSize()` 读回的就是对齐后的 U）。不带大小的重载继续取 `m_cfg_stack_size`（出厂 12 KiB）；显式调用**不改写**全局默认，也不改保护开关——保护属性始终取自 `m_cfg_stack_protect`。
- 非法值/失败（在入队前兑现，不发布半成品）：
  - `stack_size == 0` → `std::invalid_argument`
  - 页取整/追加保护页/指针差范围越界（含把旧的 `-1` 之类的负 `int` 转成 `size_t`）→ `std::length_error`
  - 内存不足 → `std::bad_alloc`；建立保护页失败 → 带 `errno` 的 `std::system_error`
  - 无 worker（未 `Start`）等的发布前拒绝 → `std::runtime_error`
  - `bool& succ` 重载不抛：上述任一失败置 `succ = false`，成功置 `true`
- 尺寸在创建后固定：不支持扩栈/换栈，也不按当前默认配置重新计算。
- 兼容边界：过去 `detail::Coroutine::Create(4096, ...)` 的大小被忽略，现在会实际分配 4 KiB（按页对齐）；栈上运行日志、断言或第三方代码时必须给足栈。detail 尺寸/计数类型改为 `size_t`，调用方升级时须重新编译，不混用旧二进制。
- `CoPool` 的固定栈属于其 worker 协程：兼容池不能按队列中的任务换栈；需要按任务声明尺寸时用尺寸路由池 `CoPool::Create(CoPoolOptions)` + `Submit(StackRequest, …)`，每个类一组固定 worker 栈。

### Processer driver adapter（B1，契约 §11）

头文件：`bbt/coroutine/detail/interface/IProcesserDriver.hpp`（`bbt::co::detail`）。运行时内部支撑接口，不暴露第三方类型；语义细节以契约 §11 为准。

#### `IProcesserDriver`

- `virtual ProcesserDriverResult OnTick(ProcesserDriverPhase phase) = 0;` — 每调度轮次 `BeforeSchedule`/`AfterSchedule` 各至多一次；只在绑定 P 的工作线程上、受管协程外调用；须短且不阻塞。返回 `Failed` 或抛异常 → 运行时转 `Failed` 态并记录。
- `virtual ProcesserDriverResult Wait(std::chrono::microseconds timeout) = 0;` — 仅在本地/global/steal 均无 runnable 后调用；`timeout` 上限沿用 `m_cfg_processer_proc_interval_us`（3000us）。driver 必须持久记忆早到 Wake。
- `virtual void Wake() noexcept = 0;` — 线程安全、有界、不等待 worker；允许外线程/并发/嵌套。

#### 枚举与 token

- `ProcesserDriverResult{Ok, Failed}`；`ProcesserDriverState{Unbound, Bound, Failed, Detaching}`；`ProcesserDriverFailure{None, Tick, Wait}`。
- `ProcesserDriverStatus`：`Ok` / `NotInitialized` / `InvalidTarget` / `InvalidDriver` / `Occupied` / `StaleToken` / `SelfDetach`。
- `ProcesserDriverToken{m_processer_id, m_generation}`：解绑凭据，代次单调非零、绑定间不重用。
- `ProcesserDriverSnapshot{m_state, m_token, m_failure, m_exception}`：`Failed` 时可读回失败来源与异常（返回 `Failed` 的异常指针为空）。

#### `Scheduler` adapter 入口

- `std::vector<ProcesserId> GetWorkerProcesserIds()` — 未初始化返回空，不惰性创建 P；调用时快照，不承诺后续绑定/定向投递目标仍有效（动态退役目标契约见 §6.2）。
- `ProcesserDriverStatus RegisterProcesserDriver(ProcesserId, std::shared_ptr<IProcesserDriver>, ProcesserDriverToken&)` — 目标必须是已登记 worker（`GetLocalProcesser()` 惰性 P 与未知 id 一律 `InvalidTarget`）；空 driver `InvalidDriver`；已有归属 `Occupied`；失败不改 `out_token`。
- `ProcesserDriverStatus QueryProcesserDriver(ProcesserId, ProcesserDriverSnapshot&)` — 合法空槽返回 `Ok` + `Unbound` 快照；目标非法 `InvalidTarget`；失败不改 `out_snapshot`。
- `ProcesserDriverStatus UnregisterProcesserDriver(const ProcesserDriverToken&)` — 同代精确校验，旧/伪 token `StaleToken`；目标 worker 线程、受管业务协程、持该代 callback lease 的线程、以及仍处运行时通知临界区（`DriverWakeDeferral` 生效）的线程调用一律 `SelfDetach`——否则终止 Wake 会穿透 deferral 在运行时锁内执行。返回 `Ok` 前已执行终止 Wake 并等全部在途 Tick/Wait/Wake 退出——这是「运行时不再调用该代」的确认，不是业务资源已物理关闭的收据。
- `void RegistCoroutineTaskOn(ProcesserId, const CoroutineCallback&, const char* desc = nullptr)` 与带 `stack_size` 重载 — 定向首投：仅入目标 worker 初始队列的偏好，无硬亲和；stealing 与挂起恢复路径不变。未初始化抛 `std::logic_error`，非法目标抛 `std::invalid_argument`。
- 上述可能分配/持锁的入口均非 `noexcept`；全部 driver 回调在整条调用链的运行时锁之外执行。

> **infra 消费者目标与已实现 API 分开：** 核心契约 [§11.5](../architecture/core-runtime-contract.md#115-infra-消费者责任r2-已确认目标尚未实现联调) 按已确认 R2 区分 owner 的短原生回调、可挂起业务协程和受保护共享接收 ring；这些是 infra 待实现的网络职责，不新增本节运行时函数。`IsInitialized()` 不证明内部 EventLoop 持续推进；宿主须让 net Run 与唯一运行时 loop 驱动执行流分开。driver `Failed` 可通过现有查询观察，解绑无 deadline，成功只确认运行时不再执行该代 driver 回调。本文列出的运行时 API 签名与行为不因消费者文档修订改变。

---

## 2. 协程注册与调用语法

头文件：`bbt/coroutine/syntax/SyntaxMacro.hpp`。`bbtco` 注册独立协程。需要按顺序拿到结果时，直接在当前受管协程内调用函数。

### `bbt_co_async` / `bbt_co_await`

开发期检查挂起标记及生命周期风险，见[协程检查指南](safety-check.md)。

```cpp
bbt_co_async int Answer()
{
    bbt_co_await bbtco_sleep(1);
    return 42;
}

void StartAnswer()
{
    bbtco [] {
        const int value = bbt_co_await Answer();
        // 在同一个协程里使用 value。
    };
}
```

`bbt_co_async` 放在返回类型前，在声明和定义上都写，表示函数**可能**挂起。`Answer()` 返回的是 `int`，不再是包装对象。调用时立即进入函数，返回值、引用、`void` 和异常都遵循 C++ 规则。返回引用时，所指对象必须活到最后一次使用。不要把原来依赖 `[[nodiscard]]` 的返回值检查误当作仍然存在；有业务需要时给函数单独声明该属性。

`bbt_co_await` 是空标记，只对应紧随其后的调用。例如 `bbt_co_await Save(Load())` 不覆盖 `Load()`，若两者都可能挂起，分别写标记。漏写标记由开发期检查器报告，而不是由普通编译保证。**它不检查协程环境。** 在原生线程误调时，参数和函数体都可能产生副作用，即使底层操作稍后拒绝也无法撤销。不要依靠旧版求值前抛异常的行为。

### 保存任务与独立提交

`bbt_co_bind(f, args...)` 立即求值并保存函数和参数（拷贝左值、移动右值），暂不调用 `f`。以下两种消费方式二选一：

```cpp
auto task = bbt_co_bind(Answer);
const int value = bbt_co_await std::move(task).Run();  // 当前受管协程中执行

auto other = bbt_co_bind(Answer);
bbt_co_fire std::move(other);                          // 提交独立协程，不等待结果
```

- `bbt_co_await std::move(task)` **不会执行任务**。执行动作是 `.Run()`，保存的操作只能移动、消费一次。`fire` 不等待结果，但提交失败仍可在调用点抛异常，后台异常按独立任务契约处理。不要把 `fire` 用在已立即求值的普通返回值上。
- 指针、视图、`std::ref` 和引用捕获都不延长对象寿命。返回引用不能指向随操作销毁的内部对象。不要把原生锁或工作线程局部状态带过挂起点。
- `bbt_co_bind` 根据可调用对象、保存的实参和结果类型保留 [Co-only 限制](#coruntimeonly)。受限操作在当前协程内用 `bbt_co_await std::move(task).Run()` 消费；`bbt_co_fire std::move(task)` 编译失败。独立任务只传普通数据，把 Co-only 对象放在任务体内。
- **不兼容变更**：把 `bbt_co_async(T)` 改为 `bbt_co_async T`，把 `bbt_co_return*` 改为原生 `return`（`void` 可自然返回）。逐个核对保存、等待和提交位置。用同一版头、库和检查插件，重新编译全部调用方；不混用新旧二进制。保留 `-Werror=return-type -Werror=unused-result`，直接丢弃带 `[[nodiscard]]` 的绑定操作仍应失败。

### `bbtco`

- 映射：`_CoHelper()-` → `RegistCoroutineTask(func, desc=nullptr)`
- 用法：`bbtco [](){ ... };` 或 `bbtco [&](){ ... };`
- 执行：detached，任意时刻任意 worker。不保证顺序。
- 必须在 `Start` 之后。注册仅存在发布前失败（无可用 `Processer` 时抛出），没有停机后拒绝分支；运行时随进程存在，不做停机。

### `bbtco_desc(desc)`

- 映射：`_CoHelper(desc)-`，`desc` 为 `const char*`
- 用法：`bbtco_desc("worker") [](){};`
- 与 `bbtco` 相同，描述写入协程。

### `bbtco_ref`

- 定义：`#define bbtco_ref bbtco [&]()`
- 用法：`bbtco_ref { ... };`（块，不是 `[]()`）。
- 捕获：引用捕获，生命周期由调用方保证。

### `bbtco_noexcept(succ)`

- 映射：`_CoHelper(succ)+` → `RegistCoroutineTask(func, bool&)`
- 用法：`bool succ; bbtco_noexcept(&succ) [](){};`
- 失败：`succ=false`，不抛。成功：`succ=true`。
- 参数是 `bool*`。

---

## 3. 让出、睡眠、查询

### `bbtco_yield`

- 映射：当前 TLS 协程 `YieldAndPushGCoQueue()`。无当前协程则空操作。
- 让出后进入就绪队列，稍后可能在其他 worker 恢复。

### `bbtco_sleep(ms)`

- 映射：`detail::Hook_Sleep(ms)`
- 仅限受管协程；`ms <= 0` 返回 `-1`，不睡眠。此宏不回退到原生睡眠。

### `GetLocalCoroutineId`

- 头文件：`bbt/coroutine/coroutine.hpp`
- 签名：`detail::CoroutineId GetLocalCoroutineId();`
- 返回：当前协程 ID；受管协程外为 `0`。
- 只读查询：不创建 Processer、不启动运行时；TLS 已许可但尚无当前协程时仍为 `0`。每次读取当前执行环境，不缓存 worker 归属。

### `GetLocalCoroutineStackSize`

- 签名：`size_t GetLocalCoroutineStackSize();`
- 返回：当前协程可用的栈字节数（页对齐后的 U，不含保护页）；受管协程外为 `0`。同一运行时内不同协程可返回不同值。
- 与 ID 查询相同，不创建 Processer、不启动运行时；TLS 未许可时返回 `0`，yield 后重新读取当前协程。

### `IsInCoroutineContext`

- 头文件：`bbt/coroutine/coroutine.hpp`
- 签名：`bool IsInCoroutineContext();`
- 返回：当前调用点是否在受管协程中。等价于 `GetLocalCoroutineId() != 0`；原生线程上不分配 `LocalThread` 辅助对象（走 `TryGetTLSInst` 冷查询槽），不创建 Processer、不启动运行时。
- 两个查询都不缓存 worker 归属、不读已析构 TLS；线程退出/LocalThread 释放后自动回到 `false`/`0`。

### `RequireCoroutineContext`

- 头文件：`bbt/coroutine/coroutine.hpp`
- 签名：`void RequireCoroutineContext();`
- 在受管协程外抛 `std::logic_error`，在受管协程中正常返回。仅限受管协程的入口应在产生副作用前检查；普通 getter、值对象、原生回调短路径不机械调用。
- 使用 `result` 的公共接口应直接读 `IsInCoroutineContext()` 并返回既有上下文错误码，不走 Require→throw→catch。

### `CoRuntimeOnly`

- 头文件：`bbt/coroutine/object/CoRuntimeOnly.hpp`
- 无状态、无虚函数、可平凡复制的基类。继承它限制整个类型，包括构造、复制/移动、析构、静态工厂和不挂起的 getter。可以在协程栈上直接构造，无需统一工厂；原生宿主需要读取状态时，在协程内读取 getter，再传不含 Co-only 句柄的普通值快照。

```cpp
struct Session : bbt::co::CoRuntimeOnly {
    int Id() const { return 42; }  // 不挂起，但仍只在协程内调用。
};

bbt_co_domain_only int GetSessionId()
{
    Session session;             // 直接在协程栈上构造和析构。
    return session.Id();         // int 不带域限制。
}
```

- `bbt_co_domain_only` / `bbt_co_native_only` 放在函数返回类型前，声明调用域前提（如 `RuntimeMain::Run*` 仅限原生宿主），不切换执行域，也不表示挂起。非 Clang 编译时注解为空。`CoRuntimeOnly` 不自动检查构造/析构，已有动态入口 guard 保留；原生端查询当前上下文时用自由函数 `IsInCoroutineContext()`，不要借 Co-only 类型的静态成员查询。
- `IsCoRuntimeOnly_v<T>` 查类型或继承关系；`HasCoDomainRestriction_v<T>` 还递归检查指针、引用、常用所有权包装和容器元素；`IsCrossDomainSafe_v<Ts...>` 只表示这些类型中没有发现限制。任务提交、池、事件和主任务完成回调会在擦除类型前拒绝已知受限类型；普通编译看不到任意闭包捕获或类型擦除后的目标。可通过 `BBT_COROUTINE_ENABLE_SAFETY_CHECK=ON` 为 `async`、`coroutine`、`copool` 和 `waitfor` 示例启用严格构建门禁，须用与头文件匹配的仓外工具和插件（见[检查指南](safety-check.md)），并打开 `CMAKE_EXPORT_COMPILE_COMMANDS`。
- 任务体的局部对象和闭包捕获有不同的析构域：局部对象随实际执行的任务在协程中退出，正常返回、异常展开或协作取消返回时都适用；闭包可在 worker 切回原生调度栈之后释放，也可能在首投失败时直接由提交侧释放（任务体根本不执行）。不要捕获 Co-only 对象、指针、引用或可升级的弱引用交给跨域任务，除非能证明所有副本的释放域及借用寿命。

### 取消

- 头文件：`bbt/coroutine/detail/Coroutine.hpp`
- 签名：`void RequestCancel() noexcept;` / `bool IsCancelRequested() const noexcept;`
- 当前协程：`g_bbt_tls_coroutine_co`（`Define.hpp`）。受管协程外为 `nullptr`。
- `RequestCancel()` 置位并尝试以取消原因触发当前等待；不强杀协程。运行中代码在检查点或等待返回后自行退出，RAII 照常。

### 诊断

- `const std::string& GetDescription() const noexcept` — `bbtco_desc` 写入的名字，未命名为空串。
- `int GetWaitInfo(CoroutineWaitInfo& out) const noexcept` — 仅协程自身、同 Processer 线程可读。

---

## 4. Chan

头文件：`bbt/coroutine/sync/Chan.hpp`，实现 `__TChan.hpp`。

### `sync::Chan<TItem, Max>`

- `Max > 0`：有缓冲，容量 `Max`。`Max == 0`：真零缓冲，读写双方就绪才完成一次交接，无隐藏存储。
- 创建：`sync::Chan<int, 8>::Create()`（返回 `SPtr`；也可直接构造栈对象 `sync::Chan<int, 8>{}`）。
- 不可拷贝。
- 多生产者/多消费者：等待的写者、读者各按入队 FIFO 匹配。

| 方法 | 挂起 | 返回 |
|------|------|------|
| `int Write(const T&)` | 缓冲满（或零缓冲未配对） | `0` 成功，`-1` 已关闭，`-2` 取消/等待失败 |
| `int Read(T&)` | 空且无等待写者 | `0` 成功，`-1` 已关闭，`-2` 错误 |
| `int ReadAll(vector<T>&)` | 会挂起 | 同上 |
| `int TryWrite(const T&)` | 否 | `0` 成功，`-1` 已关闭，`-2` 缓冲满或零缓冲无等待读者（不存值）/错误 |
| `int TryRead(T&)` | 否 | `0` 取到值，`-1` 已关闭，`-2` 无数据/错误 |
| `int TryWrite(const T&, int timeout)` | 最多 `timeout` ms | `0` 交接，`1` 超时，`-1` 关闭，`-2` 取消/错误 |
| `int TryRead(T&, int timeout)` | 最多 `timeout` ms | `0` 取到，`1` 超时，`-1` 关闭，`-2` 取消/错误 |
| `void Close()` | 否 | 见下 |
| `bool IsClosed()` | 否 | |
| `size_t size() const` | 否 | 当前缓冲数量 |
| `size_t capacity() const` | 否 | `Max` |

- 关闭语义：`Close()` 唤醒所有仍在等待的写者返回 `-1`。缓冲通道已入缓冲的残留仍可被 `Read`/`ReadAll` 按 FIFO 排空，排空后读返回 `-1`，两种 `TryRead` 关闭后直接 `-1`；零缓冲无残留，等待读写均 `-1`。
- 首胜不可撤回：交接一旦完成，随后的 `Close()`/取消不撤回已交付的值；阻塞/限时写在交接前被取消返回 `-2`。
- 异常：读端出参赋值抛异常时该次交接终止，元素不留给后续读者；零缓冲（`Max == 0`）阻塞/限时写者因此得失败，缓冲写入接纳即完成、不被读端异常反判。`ReadAll` 批量追加中途抛异常时，已追加项保留在调用方容器，已取出未追加项不回队。
- `bool operator<<(Chan&, const T&)` / `operator>>` 及 `shared_ptr` 重载：等价 `Write`/`Read == 0`。
- 析构：未关闭则 `Close()`。
- `Add*Watcher`：缓冲通道的就绪通知，不预留值或缓冲空间。
- 会挂起的读写必须在协程内。
- 缓冲 Chan 的 `TryRead()` 和 `TryRead(out, timeout)` 遇到已经关闭的通道会直接返回 `-1`，不能替代 `Read()` 排空已关闭的通道。

---

## 5. CoSelect

头文件：`bbt/coroutine/sync/CoSelect.hpp`

```cpp
int idx = sync::CoSelect()
    .CaseRead(ch1, out)
    .CaseWrite(ch2, val)
    .CaseTimeout(100)
    .Run();
```

- 在协程内调用 `Run()`。多个同时就绪的分支按伪随机顺序选择，返回从 0 起的原始注册下标。关闭也算命中：不写入 `out`，也不排空缓冲残留。`-1` 不是专门的超时码：默认分支、取消、等待失败或零缓冲写交付失败也返回 `-1`。
- 同一次 `Run()` 可以组合不同类型、不同容量的 Chan。`Chan<T,0>` 上，普通读写或另一个 `Run()` 都可以作为对端；同一 `Run()` 的两个分支不会互相配对。
- `CaseTimeout(ms)` 限制等待**配对**的时间。超时先胜就返回 `-1`，迟到对端不能交付；配对先胜后不改选。零缓冲写须等读端赋值完成，赋值抛异常时由读方捕获、写方返回 `-1`。缓冲写接纳即完成。
- `Default()` 优先于超时，全部未就绪时立即返回 `-1`。若零缓冲写已有对端，返回下标只表示配对，不等待对端赋值。
- 引用与 `SPtr` 重载都不会延长 Chan 对象的寿命；析构会关闭通道。需要正常读写时，保留 Chan 至 `Run()` 返回。`out` 必须活到 `Run()` 返回；`CaseWrite` 添加分支时按值保存待写值。

---

## 6. CoMutex / 读写锁 / RAII

### `sync::CoMutex`

- 头文件：`bbt/coroutine/sync/CoMutex.hpp`
- 创建：`sync::CoMutex::Create()` → `SPtr`
- 会等待的加锁必须在协程内。

| 方法 | 返回 |
|------|------|
| `void Lock()` | 直到获得；同协程重入 assert |
| `void UnLock()` | |
| `int TryLock()` | `0` 成功，`-1` 未获得 |
| `int TryLock(int ms)` | `0` 成功，`1` 超时，`-1` 错误 |

### `sync::CoLockGuard<Mutex>` / `CoUniqueLock<Mutex>`

- 头文件：`bbt/coroutine/sync/CoLockGuard.hpp`
- `CoLockGuard`：构造 `Lock()`，析构 `UnLock()` noexcept。持有 `shared_ptr`。不可拷贝、不可移动。
- `CoUniqueLock`：`defer_lock` / `try_to_lock` / `adopt_lock` / `try_lock_for(ms)` / 可移动。
- `try_lock()` / `try_lock_for` 返回 `bool`（`TryLock==0`）。

### `sync::CoRWMutex`

- 头文件：`bbt/coroutine/sync/CoRWMutex.hpp`
- 创建：`sync::CoRWMutex::Create()` → `SPtr`
- 写优先：有等待写锁时新读者挂起。
- `RLock` / `WLock` 成功返回 `0`，等待登记失败返回 `-1`；等待准备分配失败可抛出 `std::bad_alloc`，异常离开前释放内部锁。持读锁再取写锁不受支持。
- `TryRLock` / `TryWLock`：`0` 成功，`-1` 未获得。带 `ms`：`0` 成功、`1` 超时、`-1` 错误。
- RAII：`CoReadLock` / `CoWriteLock`（`CoLockGuard.hpp`）。构造和 `lock()` 仅在真实获锁后置 `owns_lock()==true`；底层返回失败时抛出 `std::system_error`，分配异常继续传播。失败对象不负责解锁。
- `CoUniqueLock` / `CoReadLock` / `CoWriteLock` 的 `try_lock_for(ms)` 为 `noexcept`，等待准备异常收敛为 `false`；其 `bool` 返回值不区分超时与错误。

---

## 7. CoCond

- 头文件：`bbt/coroutine/sync/CoCond.hpp`
- 创建：`sync::CoCond::Create()` → `SPtr`
- `Wait` / `WaitFor` 必须在协程内；它们不释放外部业务锁。`Notify*` 只通知当前等待者，不记住早到的通知。

| 方法 | 返回 |
|------|------|
| `int Wait()` | `0` 被唤醒，`-1` 失败 |
| `int WaitFor(int ms)` | `0` 唤醒，`1` 超时，`-1` 失败 |
| `int NotifyOne()` | `0` 唤醒了一个，`-1` 当时无等待者 |
| `void NotifyAll()` | 唤醒调用时已入队的全部等待者，之后入队者留给后续通知 |

析构时若队列非空，打调试日志。

---

## 8. CoPool

- 头文件：`bbt/coroutine/pool/CoPool.hpp`
- 创建：`pool::CoPool::Create(pool_max_co)`，协程数固定，全部 worker 用默认栈，队列无界。

| 方法 | 行为 |
|------|------|
| `int Submit(const CoPoolWorkCallback&)` / `&&` | `0` 入队，`-1` 池已停或分配/入队失败 |
| `std::future<void> SubmitWithFuture(...)` | 空 future = 提交失败；任务异常在 `get()` 抛出 |
| `void SetExceptionCallback(function<void(exception_ptr)>)` | `nullptr` 恢复仅计数 |
| `uint64_t GetUnhandledExceptionCount() const noexcept` | 未被回调/future 接住的异常数 |
| `void Release()` | 停止 `Submit`；等运行中协程退出；丢弃未执行任务；带 future 的以 `broken_promise` 兑现。可重复调用。在池自身 worker 内调用抛 `std::logic_error`（自等待） |

尺寸路由池使用 `pool::CoPool::Create(options)`，其中 `options` 为 `CoPoolOptions`。每个类给出不可变 `StackRequest`、固定 `worker_num`
与 `queue_capacity`，只路由精确 `(U, protect)`：

| 方法 | 行为 |
|------|------|
| `Create(const CoPoolOptions&)` | 非法类、重复规范化键、超出现有 `StackPool` 预算时抛异常，且不留下半成品池 |
| `CoPoolSubmitStatus Submit(StackRequest, ...)` | `Accepted` / `NoExactClass`（含未携带尺寸）/ `QueueFull` / `Released` / `AllocationFailed` |
| `Submit(callback)` / `SubmitWithFuture(...)` | 尺寸路由池没有默认类，直接拒绝（`-1` / 空 future） |

池内任务挂起占用那条池协程；每类 worker 数固定，挂起任务只占本类一个 worker。任务异常被隔离，不打爆调度器。
禁止同一池内的等待依赖（任务 A 等待提交到同一池的任务 B），池不做死锁检测；有等待依赖的模块用独立类或独立池。

---

## 9. 事件等待

### `bbtco_wait_for(fd, event, ms)`

- 头文件：`SyntaxMacro.hpp`；实现 `_WaitForHelper.cc`
- 前置：必须在协程内，否则 assert。
- 行为：构造即挂起，直到 fd 事件或超时。正常返回不区分 fd 就绪与超时；登记失败或等待被取消抛 `std::runtime_error("wait for failed!")`。需要区分就绪、超时或取消时用 `sync::CoWaiter`（见下）。
- `event`：`bbtco_emev_readable` / `writeable` / `timeout` / `close` / `finalize` / `persist`（`bbt::pollevent::EventOpt`）。

### `bbtco_ev_*`

事件就绪后再注册一个协程：

| 宏 | 含义 |
|----|------|
| `bbtco_ev_r(fd)` / `bbtco_ev_w(fd)` | 可读 / 可写，无超时 |
| `bbtco_ev_rc` / `bbtco_ev_wc` | 带 finalize |
| `bbtco_ev_rt(fd, timeout_ms)` / `bbtco_ev_wt` | 带超时 |
| `bbtco_ev_t(timeout_ms)` | 纯超时，`fd=-1` |

`with_copool` 变体把回调提交到指定 `CoPool`。定义见 `SyntaxMacro.hpp`。

### 外部回调和 fd：`sync::CoWaiter`

包含 `<bbt/coroutine/sync/CoWaiter.hpp>`。`sync::CoWaiter::Create()` 创建一个等待位，不缓存提前到达的通知。若第三方提交操作可能同步完成，在受管协程中用 `WaitWithCallback(options, on_registered, &payload)`：登记成功后才在 `on_registered` 中投递；该回调不可挂起。外部完成回调使用 `Notify(CoEventValue::From(value))`，由恢复后的等待者取值。

`on_registered` 在切回 worker 的调度栈并登记成功后执行一次，其布尔返回值不撤销等待。若完成可能早于登记，由调用方保存完成谓词，在登记回调中复查并补发 `Notify()`。`CoWaiter::Cancel()` 只停用本次通知，不会主动唤醒等待者，也不是协程级取消。

`bbt::co::WaitOptions::deadline` 是 `steady_clock` 截止时间。先检查 `WaitStatus`：仅 `Completed` 可能携带完成载荷；区分 `TimedOut`、`Cancelled`、`AlreadyWaiting`、`InvalidContext` 和 `RuntimeUnavailable`。需要区分 fd 就绪、完成或超时时，使用 `Wait(sync::CombinedWaitOptions)`，按 `CombinedWaitStatus` 分支；就绪不是已读到业务数据。可运行的两种写法见[回调和 fd 示例](../../examples/socketpair_adapter/main.cc)。

### 一次性广播：`sync::CoSignal`

创建：`sync::CoSignal::Create()` → `SPtr`（也可直接栈构造）。通知方从原生线程或协程调用 `signal->Notify()`；等待方在受管协程内调用 `signal->Wait()`，也可传 `WaitOptions{deadline}`。所有等待者共享同一个通知，早到不丢，晚到也不消耗。调用方须保持信号存活到相关调用返回；`Notify()` 返回不代表等待者已执行或资源已排空。

例如轮询协程用 `closing.Wait(WaitOptions{next_tick})`：`Completed` 表示收到关闭通知，应退出；`TimedOut` 表示轮询间隔已到，可以继续。`Cancelled` 表示本协程被取消，其他失败按 `WaitStatus` 处理。单个异步操作的结果交付仍用 `CoWaiter`，不是一次广播。

### `bbt::pollevent::Event`（底层等待对象）

- 头文件：`bbt/pollevent/Event.hpp`；`bbtco_wait_for` / `bbtco_ev_*` 与 `CoPoller` 的单次等待由它承接。
- 所有权：`StartListen` / `Trigger` 是异步登记入口，要求 Event 已由 `std::shared_ptr` 持有——完成回调只持 weak 引用，执行期间再 lock 保活；未由 shared_ptr 持有时返回 `-1`。构造、`CancelListen` 与析构不要求 shared ownership，栈对象可用于这些路径。
- 线程模型：每对象一把 mutex，串行化 `StartListen` / `CancelListen` / `Trigger` 与 asio 完成回调内的 timer/descriptor 操作；用户回调在锁外调用与销毁。
- 轮次：`StartListen` / `CancelListen` 推进轮次；`Trigger` 只快照当前轮次、取消底层等待并分别 post，不使先前已排队的 Trigger 失效。只有后续 `StartListen` / `CancelListen` 会淘汰旧 post；过期成功完成按轮次丢弃，PERSIST 重挂前再次校验，不复活已取消的监听。
- `CancelListen(need_close_fd)`：只撤销本轮等待并归还 asio 对象与内部 dup fd，不调用 `restart()` / `poll()` 驱动 io_context；已排队的完成由下一次驱动派发（`EventLoop` 或 `CoPoller` 的 poll）并丢弃。`need_close_fd=true` 时用户 fd 只关闭一次；析构走同一路径，不抛异常。
- 交付边界：完成回调在持锁时校验轮次，用户回调在锁外调用；已通过校验的那一次交付若与另一线程的 `StartListen` / `CancelListen` 并发，仍可能在新一轮开始或取消返回后到达一次，但不会再重挂 PERSIST，也不会继续交付后续事件。

---

## 10. Hook / I/O

头文件：`bbt/coroutine/detail/Hook.hpp`（随 `coroutine.hpp` 引入）。

在受管协程中，受支持的阻塞调用可转为协程等待；未启用协程调度的原生线程不会转为协程等待。`close` 在两种情况下都跟踪 fd 的关闭。拦截：

- 套接字：`socket` / `connect` / `accept` / `accept4` / `close` / `read` / `write` / `send` / `recv` / `sendto` / `recvfrom` / `sendmsg` / `recvmsg` / `readv` / `writev`
- 时间：`sleep` / `usleep` / `nanosleep` / `clock_nanosleep`
- 多路复用：`poll` / `select` / `pselect`
- DNS：`getaddrinfo` / `getnameinfo` / `gethostbyname` / `gethostbyaddr`

约束：

- 协程 IO 期间临时 `O_NONBLOCK`，返回时恢复原 flags。
- `MSG_DONTWAIT` 立即返回。
- `SO_RCVTIMEO` / `SO_SNDTIMEO` 按协程 deadline 有界返回 `-1`/`EAGAIN`。
- 超时以毫秒计，亚毫秒向上取整；数据与超时同刻到达时先重试 syscall，可能返回数据。`Hook_Connect` 未接入 `IoTimeout`，不承诺有界 `ETIMEDOUT`。
- `IoTimeout` 当前以 `int` 毫秒存储；超出其可表示范围的 `timeval` 未提供可靠转换保证，不能依赖它保持有界等待（`Hook.cc` 的转换尚无溢出保护）。这不是无限等待的受支持契约。
- 等待中 fd 被 close：唤醒后不重试跨代 fd 上的 syscall，直接返回 `-1`/`EBADF`（#370 代际校验）。精确覆盖 close 的三类交错：已 park 的等待被 `BeginFdClose` 摘表唤醒；事件已就绪但协程尚未恢复时 close+reuse（恢复侧 epoch 比对拦截）；以及 `close` 声明与 `close` 返回之间的窗口内建立的新等待（establish 时观察到 closing，等待被锁存为 CLOSED，恢复侧按 `EBADF` 收口）。三种情形旧操作都不会在复用后的同号新对象上重试、也不会把旧 fd 的 flags/偏移回写到新对象。
- 不支持多线程对同一 fd 并发走 Hook IO。

---

## 11. 配置

- 头文件：`bbt/coroutine/detail/GlobalConfig.hpp`
- 访问：`g_bbt_coroutine_config`
- 非线程安全，`Start` 前设置。

| 字段 | 默认 | 说明 |
|------|------|------|
| `m_cfg_max_coroutine` | `65535` | 超过再注册抛异常 |
| `m_cfg_stack_size` | `1024 * 12` | 省略大小时的默认栈字节数（12 KiB）；显式入口不读它 |
| `m_cfg_stack_protect` | `true` | 保护页（栈自身属性），溢出 `SIGSEGV` |
| `m_cfg_static_coroutine` | `0` | 启动时预创建数量（只对默认 U/保护桶预热，裁剪到 `m_cfg_stackpool_max_alloc_size`） |
| `m_cfg_stackpool_min_alloc_size` | `128` | 定时回收的全池最低保留数（不是每桶下限）；显式清缓存不受它限制 |
| `m_cfg_stackpool_max_alloc_size` | 同 `m_cfg_max_coroutine` | 跨桶「同时借出 + 申请中」的总上限，不是每桶上限或内存字节预算 |
| `m_cfg_static_thread_num` | 构造时 `hardware_concurrency()`，不可用时 `1` | initial worker 数；Start 前显式改成 `0` 非法，不识别用户是否显式设置 |
| `m_cfg_processer_priority_runtime_budget_us` | `{50, 150, 200, 600}` | CFS 的 LOW/NORMAL/HIGH/CRITICAL 相对服务权重；沿用旧字段名，已不再是每轮微秒预算。记账除以 `max(1, weight)`，零值不会禁用该优先级；Start 前设置 |
| `m_cfg_processer_auto_scale` | `false` | 初始自动策略开关；运行期不能并发改配置字段 |
| `m_cfg_processer_min_num` / `m_cfg_processer_max_num` | `0` / `0` | 各自回退 initial；解析后 `1 <= min <= initial <= max <= INT_MAX` |
| `m_cfg_processer_scale_interval_ms` | `100` | `[1, chrono::milliseconds::rep 最大值]` ms |
| `m_cfg_processer_scale_up_samples` / `m_cfg_processer_scale_down_samples` | `3` / `3` | 连续命中次数，各在 `[1, SIZE_MAX]` |
| `m_cfg_processer_scale_step` | `1` | 每拍至多改变的数量，`[1, INT_MAX]`，实际受 min/max 约束 |
| `m_cfg_processer_scale_up_busy_percent` / `m_cfg_processer_scale_down_busy_percent` | `80` / `20` | 各在 `[0,100]` 且 down<=up；不依赖 stall 告警开关 |
| `m_cfg_processer_scale_up_queue_watermark` / `m_cfg_processer_scale_down_queue_watermark` | `1` / `0` | 全局加 active 本地 runnable 近似总数，各在 `[0,SIZE_MAX]`，up>=1 且 down<=up；不作排空证明 |
| `m_cfg_scan_interval_ms` | `1` | 调度扫描间隔 |
| `m_ext_coevent_exception_callback` | `nullptr` | detached 异常回调；回调不得再抛给运行时 |
| `m_unhandled_exception_count` | `0` | 无回调时计数 |
| `m_cfg_worker_stall_warn_ms` | `0` 关 | worker 单次执行超过该毫秒告警 |
| `m_ext_worker_stall_callback` | 默认 stderr | 调度线程调用，勿阻塞 |

`bool GlobalConfig::ResolveProcesserScalingBounds(ProcesserScalingBounds& out_bounds) const noexcept` 校验全部扩缩容字段（auto 关闭也校验），成功返回 true 并写 `m_initial_num/m_min_num/m_max_num`；失败返回 false，输出与原始配置不变，不启动线程。`ProcesserScalingBounds` 与 helper 位于 `GlobalConfig.hpp`，供核心启动路径消费。

扩缩容策略：queue>=up **或** busy>=up 连续命中时扩容；queue<=down **且** busy<=down 连续命中时缩容。双向计数独立，不命中即复位；相等阈值同拍双向命中时仅选扩容，提交后双向复位，每拍至多一批。运行期通过上面的控制入口切换，不直接并发改配置；详见契约 §6.1–§6.3。

其余 `m_cfg_processer_*` 与栈池参数是内部调优，见头文件。

---

## 12. io 共享 executor

### `io::GetExecutor`

- 头文件：`bbt/coroutine/io/IoExecutor.hpp`
- 签名：`boost::asio::any_io_executor GetExecutor();`
- 说明：返回 CoPoller 全局 EventLoop 所持同一 io_context 的 executor（`any_io_executor` 投递句柄），供上层适配层把 Asio 异步操作接入既有协程事件循环。投递的 handler 只由 Scheduler 现有 `PollOnce` 在驱动线程兑现：默认后台模式即 Scheduler 调度线程（S）；`NO_LOOP` 模式即调用 `LoopOnce` 的驱动线程（首个调用 `PollOnce` 的线程）；`SCHE_LOOP` 模式即执行调度循环的当前线程。
- 约束（仅限定共享 executor 的使用方式）：不得为它创建新线程或独立 io_context 驱动；句柄不暴露原始 io_context，无法 stop/restart/run。生命周期由 CoPoller 单例保证，与运行时一样随进程存活。
- 边界：上层网络域使用自有 context，不经本句柄投递；当前已确认的消费者目标通过 Processer driver 在 P 的非业务协程边界推进，不额外创建网络 I/O 线程。详见契约 §11.3–§11.6；目标说明不是消费者实现或联调证据。

## 13. 对象身份与创建观测

对象观测与 Co-only 是两个维度：任何「有身份、有生命周期」的运行时实体都可以走这条路径，而是否只允许在协程域使用由 `CoRuntimeOnly` 各自决定。统计只记真实创建/实际析构，`Close`/`Stop` 不减 `alive`，也不是业务收口或物理资源释放的凭据。

### `CoObject` / `CoObjectInfo`

- 头文件：`bbt/coroutine/object/CoObject.hpp`、`bbt/coroutine/object/interface/ICoObject.hpp`
- `CoObject` 继承 `ICoObject` 与 `MemberBase<CoObjectId, CoObject>`；`GetObjectInfo()` 返回身份快照，`GetMemberId()` 返回登记用的 key（默认即 `id`）。
- `CoObjectInfo{id, kind, name}`：id 进程内严格递增、不复用；无代际字段。`CreateObjectInfo(kind, name)` 只分配身份，不写入 `CoObjectManager` 索引，也不改变 `GetCoObjectStats(kind)`；运行时未初始化抛 `std::logic_error`，溢出抛 `std::overflow_error`。
- 默认构造的 `CoObject()` 保护给 creator 用：出厂时还没有身份，由 `ManagerBase::Create` 在交付前统一补登，不要在外部直接依赖零身份。

### `ManagerBase` / `MemberBase`

- 头文件：`bbt/coroutine/object/ManagerBase.hpp`（`MemberBase.hpp` 只是同族薄入口）。
- `ManagerBase<TKey,TMember>::Create(key, kind, name, creator)`：立即调用一次 creator，把返回 owner 的成员在锁内登记、提交统计并原样交回。key 冲突、creator 抛异常或返回空 owner 都不提交，不把未登记对象误析构扣减。
- `Create(kind, name, creator)` 便捷入口仅对 `TKey == CoObjectId` 开放，用对象身份本身当 key。
- `GetObjectInfo(key)` 返回 `std::optional<CoObjectInfo>` 快照；shared_ptr 成员索引只保存 `weak_ptr`，查询时只 lock 一次取短暂引用，不缓存、不跨锁外等待持有。Manager 早于成员销毁时 Member 靠独立记账状态安全完成一次销毁计数。
- `MemberBase` 的构造/拷贝/移动均不可用于用户侧；析构 `noexcept`、不挂起、不调用业务虚回调、不访问已析构派生对象。

### `MakeCoObject<T>`

```cpp
template<class T, class Creator>
auto MakeCoObject(std::string kind, std::string name, Creator&& creator)
    -> decltype(std::forward<Creator>(creator)());
```

- 薄转发到进程级 `CoObjectManager`（`GetCoObjectManager()`）：不重新分配 ID、不重复登记，原 owner/deleter 原样返回。
- 若 creator 返回的对象类型继承 `CoRuntimeOnly`，在 creator 调用前先 `RequireCoroutineContext()`，失败即拒绝、不调用 creator；其他类型不限域。
- creator 是零参闭包，返回非空 `unique_ptr<T,D>`、`shared_ptr<T>` 或可解引用的合法 owner；`unique_ptr` 类型成员索引不持所有权，`shared_ptr` 类型索引持 `weak_ptr`。

### `CoObjectStats` / `GetCoObjectStats`

```cpp
struct CoObjectStats {
    std::uint64_t created_total;
    std::uint64_t destroyed_total;
    std::uint64_t alive;
    std::uint64_t peak_alive;
};
CoObjectStats GetCoObjectStats(std::string_view kind) noexcept;
```

- 成功创建计 `created_total`、实际析构计 `destroyed_total`；任一快照满足 `created_total - destroyed_total == alive`。
- 四个字段来自同一临界区，因此并发读到的每个快照都自洽（`created_total - destroyed_total == alive`、`peak_alive >= alive`）。锁在计数累加器内部，调用方不需要自行拼接锁协议；该保证来自一次快照的同步读取，不表示四个独立 atomic 也能提供同样结果。
- `Close`/句柄移动/Manager 先析构都不扣 `alive`；未知 kind 返回全零快照。查询 `noexcept`、不分配、不依赖 Co 上下文或静态析构次序。

### 口径提醒

工厂自身构造/登记失败不留下活记录；外部安装（framework `Registry`/infra 绑定）是另一笔事务，其失败只应释放已经成功创建的对象，形成一对 created/destroyed 后 `alive` 回基线，不撤销历史 `created_total`。进程寿命的 runtime 内核对象沿既有原生入口接观测，存活基线单列，不把它们改为 Co-only 或在 `main` 返回时销毁。

## 14. 运行时基础统计

包含 `<bbt/coroutine/coroutine.hpp>`，或从 `<bbt/coroutine/stats/RuntimeStats.hpp>` 直接使用 `bbt::co` 下的全局查询。这些统计常驻采集，不依赖 `BBT_COROUTINE_PROFILE`（构建选项 `PROFILE`）。全局查询和下面的成员查询均为 `noexcept`，可在任意原生线程或受管协程中读取，不会启动运行时。调用成员查询时，须持有仍存活的池或通道；查询的执行域不改变业务操作本身的限制。部分查询会短暂持锁，不保证无锁。

- **时间**：全局快照的 `origin_time_ns` 和 `sample_time_ns` 是同一 `steady_clock` 时间基准下的纳秒值，不是墙钟时间。进程内共享固定起点，`origin_time_ns <= sample_time_ns`；两者之差是距该起点的纳秒数。池与通道实例快照不带时间戳。
- **字节与计数**：`*_bytes` 的单位是字节。其余数值字段分别按任务、worker、栈、等待、通道元素或操作次数计，不是速率。累计计数不重置：全局计数随进程累积；实例计数随该实例累积，关闭或排空不清零。`live`、`running`、`queued`、`active_*` 等当前量可以下降；`peak_*` 是历史峰值。
- **一致性**：栈池和单通道分别在同一把锁下取快照。调度器、任务池及其他进程级快照的字段可能来自略有先后的观察点；不能用读到的若干计数替代同步、完成通知或排空确认。

| 查询 | 返回值及统计口径 |
| --- | --- |
| `GetSchedulerStats()` | `SchedulerStats`：提交尝试、接纳、拒绝和当前存活/挂起/运行量。`scheduled_total` 按恢复次数记，`completed_total` 按结束的协程记，`suspended_total` 按挂起次数记；steal 按搬运的任务记，`migrated_in_total` 按实际换 worker 恢复记。`workers` 只列当前 active worker；累计值保留已退役 worker 的贡献。 |
| `GetStackPoolStats()` | `StackPoolStats`：栈的借出、空闲、待分配和峰值；缓存查询记 hit/miss，合法归还记 return，回收记 recycle。`buckets` 按页对齐的可用字节数及保护属性分组；字节计数不含保护页。空桶移除不会抹掉全池历史。 |
| `CoPool::GetStats() const` | `pool::CoPoolStats`：`submitted_total` 只计已接纳任务，`completed_total` 包含执行后抛出异常的任务，不含 `cancelled_on_drain_total`。队满、封口、无匹配尺寸各有拒绝计数，未被 future 或异常回调处理的异常单独计数。`running` 包含已开始但挂起的任务；路由池有 `classes` 明细，兼容池无界（`queue_capacity == 0`），并发时 `queued` 为估计值。 |
| `GetWaitStats()` | `WaitSubsystemStats`：`poll_event` 计 `CoPollEvent` 注册、触发、撤销与当前活动事件；fd、timer、custom 分类可以重叠。`waiter` 计 `CoWaiter` 调用及结果，包括完成、fd 就绪/关闭、超时、取消、占用冲突和无效上下文。一次等候可能同时贡献事件计数与等待计数，也可能在未注册事件时直接返回。 |
| `GetSyncStats()` | `SyncStats`：互斥锁与读写锁区分快路径获锁、竞争、超时和成功唤醒，读写分别计数。条件变量区分 `NotifyOne` / `NotifyAll` 调用与实际送达的唤醒；一次性信号区分已就绪的快路径与登记后完成，另外计通知、送达、超时与取消。各类 `active_waiters` 是当前量。 |
| `Chan<T, Max>::Stats() const`（含 `Max == 0`） | `ChanInstanceStats`：容量、缓冲元素数、排队读写者和关闭状态的快照；零缓冲的容量和缓冲量始终为 0，已配对但等待回执的操作不计作排队者。读写分别计即时成功、进入等待、超时、返回已关闭和失败（包括取消）；进入等待与之后的结果不是互斥分类。 |
| `GetChanSelectStats()` | `ChanSelectStats`：全进程通道收发完成、进入等待、超时、取消及返回已关闭的次数。`select_total` 按 `Run()` 调用记，区分命中返回下标、默认、超时、取消和失败。失选分支不贡献收发完成或选择完成；命中关闭分支仍可返回下标，不表示交付了值。 |

尚未创建调度器或全局栈池时，相应查询返回带时间戳的零计数。调度器、栈池或路由池的明细分配失败时，仍返回总数，对应的 `workers`、`buckets` 或 `classes` 为空。

## 15. 外部执行体接入（`ExternalContext.hpp`）

显式包含 `<bbt/coroutine/ExternalContext.hpp>` 使用；不改变既有有栈 C++ 协程调用，默认核心构建不引入脚本语言依赖。

| 接口 | 描述 |
| --- | --- |
| `AcquireExternalWorkerPin(target, out_token)` / `ReleaseExternalWorkerPin(token)` | 在与缩容互斥的线性化点获取/释放固定 Worker 同代归属凭证；多域可共享同一 Worker，归属生效或在途固定任务未排空期间缩容跳过该 Worker（候选不足返回 `ProcesserResizeResult::Busy`，`GetLastShrinkRestriction()` 返回 `ExternalShrinkRestriction::ExternalPin`）。 |
| `GetExternalWorkerPinCount(target)` / `GetLastShrinkRestriction()` | 查询指定 Worker 生效归属计数及最近一次缩容受限原因。 |
| `IsInExternalCoroutineContext()` / `IsOnSchedulerWorkerThread()` | 查询当前线程是否处于外部执行体切片域、或位于任意调度器 Worker 线程（同步阻塞等待目标 Worker 的宿主入口如 VM 创建/关闭须先确认返回 `false`）。 |
| `SubmitExternalTask(options, context)` / `SubmitExternalTaskFactory(options, factory)` | 提交返回式外部执行体或跨线程构造配方（拒绝 `CoRuntimeOnly` 类型）；不申请原生协程栈。`ExternalTaskOptions` 指定 `ExternalPlacement::AnyWorker` 或 `FixedWorker` + `worker_pin` 及可选终态观察回调 `on_complete`。 |
| `ExternalAction::Ready()` / `Wait(req)` / `Complete()` / `Fail(msg, ex)` | 外部 `Resume(const ExternalResumeInput&)` 的单次返回动作。 |
| `ExternalCancelToken` | 弱引用取消凭证；`RequestCancel()` 在锁外中断当前等待，不延寿外部状态或 VM。 |
| `ExternalWait::SleepFor(dur)` / `SleepUntil(deadline)` | 定时睡眠等待请求；自然到点交付 `WaitCompleted`，取消交付 `WaitCancelled`。 |
| `ExternalWait::OneShot(out_handle, deadline)` | 单轮一次性唤醒请求；`ExternalOneShotHandle::Notify([value])` 线程安全且绑定单轮，轮次结束后迟到通知返回非零且不会唤醒后续轮次。 |

### 共享四类同步原语（`ExternalSync.hpp`）

显式包含 `<bbt/coroutine/ExternalSync.hpp>`，与原生 `CoSignal`、`CoMutex`、`Chan<T, 0/N>`、`CoSelect` 操作同一批实例：

| 接口 | 描述 |
| --- | --- |
| `ExternalWaitSignal(signal, options)` | 外部等待共享 `CoSignal`；通知直接调用 `signal->Notify()`。 |
| `TryLockExternalMutex(mutex, out_lease)` / `ExternalWaitMutexLock(mutex)` / `ExternalWaitMutexTryLock(mutex, deadline)` | 外部立即、阻塞与限时获取共享 `CoMutex`，获锁返回绑定任务与代次的 `ExternalMutexLease`；`lease.Unlock()` 校验所属协程，析构自动一次性释放。 |
| `TryReadExternalChan(ch)` / `TryWriteExternalChan(ch, item)` / `ExternalWaitChanRead(ch)` / `ExternalWaitChanTryRead(ch, ms)` / `ExternalWaitChanWrite(ch, item)` / `ExternalWaitChanTryWrite(ch, item, ms)` | 外部操作共享 `Chan<T, 0/N>`；读结果携带一次性 `ExternalChannelDelivery<T, Max>`，转换成功后调用 `Confirm()`，失败调用 `Fail()`（未确认析构自动 `Fail()`）。 |
| `ExternalSelectBuilder` | 每次调用独占的多路选择构造器（`.CaseRead(ch)` / `.CaseWrite(ch, val)` / `.CaseTimeout(ms)` / `.Default()` / `.BuildWaitRequest()`），交付 `ExternalSelectResult`（含原始 `index`、`closed`、`has_value` 及 `delivery`）。 |

### 独立接入示例与生命周期要点

```cpp
#include <bbt/coroutine/ExternalContext.hpp>
#include <bbt/coroutine/ExternalSync.hpp>

struct MyExternalTask {
    bbt::co::sync::CoMutex::SPtr mtx;
    bbt::co::sync::Chan<int, 0>::SPtr ch;
    bbt::co::ExternalMutexLease held_lease;
    int step{0};

    bbt::co::ExternalAction Resume(const bbt::co::ExternalResumeInput& in) {
        if (step == 0) {
            ++step;
            return bbt::co::ExternalAction::Wait(bbt::co::ExternalWaitMutexLock(mtx));
        }
        if (step == 1) {
            if (in.reason != bbt::co::ExternalResumeReason::WaitCompleted)
                return bbt::co::ExternalAction::Fail("mutex wait failed");
            auto* lease = in.wait_result.TryGet<bbt::co::ExternalMutexLease>();
            if (!lease || !lease->Valid())
                return bbt::co::ExternalAction::Fail("missing lease");
            held_lease = std::move(*lease);  // 跨切片持锁须移出 wait_result
            ++step;
            return bbt::co::ExternalAction::Wait(bbt::co::ExternalWaitChanRead(ch));
        }
        if (auto* res = in.wait_result.TryGet<bbt::co::ExternalChannelReadResult<int, 0>>()) {
            if (res->status == bbt::co::ExternalChannelStatus::Ok && res->delivery) {
                int v = res->delivery->TakeValue();  // 仅移出值，尚未结算回执
                (void)v;
                res->delivery->Confirm();            // 转换成功后显式结算成功回执
            }
        }
        (void)held_lease.Unlock();  // 未显式 Unlock 时在析构或任务终态前自动释放一次
        return bbt::co::ExternalAction::Complete();
    }

    void Destroy(bbt::co::ExternalDestroyReason) noexcept { held_lease = {}; }
};
```

- **`ExternalResumeInput::wait_result` 借用寿命**：仅覆盖本次 `Resume(input)` 调用。运行时在 `Resume` 返回（含抛异常）后立即清空 `wait_result` 与 `payload`，再进入下一轮 `Wait` 或 `Destroy` / `on_complete`；未移走的 `ExternalMutexLease` 立即释放，未确认的 `ExternalChannelDelivery` 立即自动 `Fail()`。
- **`ExternalMutexLease` 移动与释放**：move-only；显式 `Unlock()` 校验调用协程（错协程返回 `WrongCoroutine`、重复释放返回 `AlreadyReleased`）；跨切片持锁应保存在外部任务状态中，并在 `Destroy` / 域关闭时确定性释放（不依赖脚本 GC）。
- **`ExternalChannelDelivery` 责任区分**：`ValueRef()` / `TakeValue()` 只读取或移出值，不结算回执；转换成功后必须调用 `Confirm()`，转换失败调用 `Fail()`（未确认析构自动 `Fail()`）。零缓冲写者按 `Confirm` / `Fail` 收到成功或失败，已接纳的缓冲写不受读端失败反判。
- **等待建立与取消失败映射**：`ExternalResumeReason` 区分 `FirstRun`、`Yielded`、`WaitCompleted`、`WaitTimedOut`、`WaitCancelled`、`WaitFailed`。消费方应先检查 `input.reason`，再检查 `input.wait_result.TryGet<T>()` 是否非空：原语正常生成的失败结果可在 `wait_result` 中携带 `ExternalChannelStatus::Failed` 或 `ExternalSelectStatus::Failed`，而通用等待建立异常（如 `TryFastComplete` / `CreateEvent` 抛异常或 OOM）通过 `reason = WaitFailed`、`error_code` 与 `error_exception` 交付，`wait_result` 可为空；空句柄或无效等待请求不会使任务卡死。
- **跨线程与宿主调用域前置**：`LuaVmDomain::Create`、`RunOnOwner`（跨 Worker）、`WaitClosed` 等可能阻塞等待目标 Worker 的宿主入口，只能在非调度器 Worker 线程（`!IsOnSchedulerWorkerThread()`）调用；在所属 Worker 上仅允许异步关闭或就地非阻塞收口。
- **跨动态库（DSO）边界**：固定非模板结果类型（`ExternalMutexLease`、`ExternalChannelWriteResult`、`ExternalSelectResult`）通过 `libbbt_coroutine.so` 导出符号识别类型标签，可跨动态库/隐藏可见性边界安全 `TryGet`；头模板结果类型（`ExternalChannelReadResult<T, Max>`、`ExternalChannelDelivery<T, Max>`）跨 DSO 传递时要求构造方与读取方位于同一模块或开启符号合并可见性。

### 可选 Lua 5.4.9 消费端样例与构建方式

核心库默认构建不探测、不下载、不链接 Lua。`tests/lua/LuaCoroutineHost.hpp` 仅通过上述公开头文件（不引用 `detail/`）提供真实 C Lua 5.4.9 的 `FixedWorker` 宿主适配样例，默认关闭；需要运行真实 Lua 集成验证时显式传入 CMake 参数（配置期校验 Lua 5.4.9 头文件版本宏及所需 Lua 5.4 C API 符号的编译链接兼容性，缺失或链接不兼容时配置失败；静态库本体的精确补丁版本由所提供制品来源保证）：

```bash
cmake -S . -B build-lua -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DNEED_TEST=ON \
  -DBBT_ENABLE_LUA_TESTS=ON \
  -DBBT_LUA_INCLUDE_DIR=/path/to/lua-5.4.9 \
  -DBBT_LUA_LIBRARY=/path/to/liblua54.a
```

---

## 附录 A. 速查表

详细语义以正文各节为准。

### 基础 API

| 宏/函数 | 描述 | 示例 |
|---------|------|------|
| `bbtco` | 创建协程 | `bbtco [](){}` |
| `bbtco_desc(name)` | 创建带描述的协程（描述可被诊断现场读回） | `bbtco_desc("worker") [](){}` |
| `bbtco_ref` | 创建引用捕获的协程 | `bbtco_ref {}` |
| `bbtco_noexcept(&succ)` | 注册协程，失败时置 `succ=false` 而不抛异常 | `bool succ; bbtco_noexcept(&succ) [](){};` |
| `bbtco_yield` | 协程让出 CPU | `bbtco_yield;` |
| `bbtco_sleep(ms)` | 协程睡眠指定毫秒 | `bbtco_sleep(1000);` |
| `GetLocalCoroutineId()` | 获取当前协程 ID | `auto id = GetLocalCoroutineId();` |

### 同步原语

| 类型 | 创建方式 | 主要方法 | 描述 |
|------|----------|----------|------|
| `Chan<T, Size>` | `sync::Chan<int, 100>::Create()` | `Write()`, `Read()`, `TryWrite()`, `TryRead()`, `Close()`, `IsClosed()`, `<<` / `>>` | 协程间通信通道（`Size=0` 为无缓冲，写阻塞至读端取走） |
| `CoSelect` | `sync::CoSelect()` | `CaseRead()`, `CaseWrite()`, `CaseTimeout()`, `Default()`, `Run()` | 多 Chan 复用，返回分支下标；`-1` 表示未命中或交付失败 |
| `CoMutex` | `sync::CoMutex::Create()` | `Lock()`, `UnLock()`, `TryLock()` | 协程互斥锁；RAII 用 `CoLockGuard<CoMutex>` |
| `CoRWMutex` | `sync::CoRWMutex::Create()` | `RLock()`, `WLock()`, `RUnLock()`, `WUnLock()`, `TryRLock()`, `TryWLock()` | 协程读写锁；RAII 用 `CoReadLock` / `CoWriteLock` |
| `CoLockGuard<Mutex>` | `sync::CoLockGuard<CoMutex> g(lock)` | 构造加锁，析构解锁 | 通用 RAII 守卫（另有 `CoUniqueLock`） |
| `CoCond` | `sync::CoCond::Create()` | `Wait()`, `NotifyOne()`, `NotifyAll()` | 协程条件变量 |
| `CoSignal` | `sync::CoSignal::Create()` | `Notify()`, `Wait()` | 一次性协程广播信号 |
| `CoWaiter` | `sync::CoWaiter::Create()` | `Wait()`, `WaitWithCallback()`, `Notify()`, `Cancel()` | 单等待位异步等待/唤醒原语 |
| `CoPool` | `pool::CoPool::Create(size)` 或 `pool::CoPool::Create(options)` | `Submit()`, `SubmitWithFuture()`, `Submit(StackRequest, …)`, `Release()` | 协程池（`Release` 取消式停机：等运行中退出、排空未执行；池 worker 内调用抛 `std::logic_error`） |

### 事件等待

| 宏 | 描述 | 示例 |
|----|------|------|
| `bbtco_wait_for(fd, event, timeout)` | 等待文件描述符事件 | `bbtco_wait_for(fd, bbtco_emev_readable, 1000)` |
| `bbtco_emev_readable` | 可读事件 | 等待 fd 可读 |
| `bbtco_emev_writeable` | 可写事件 | 等待 fd 可写 |
| `bbtco_emev_timeout` | 超时事件 | 纯超时等待 |

### 入口与调度器控制

| 方法 | 描述 | 示例 |
|------|------|------|
| `int bbtco_main()` + `BBTCO_MAIN()` | 应用入口：runtime 生成 native `main`，负责配置冻结、Start、hook、提交主任务与只等主任务 | 每个可执行定义一次 `bbtco_main` |
| `setup_runtime()` + `BBTCO_MAIN_WITH_SETUP*` | Start 前设置既有 GlobalConfig 的全部启动字段；完成后配置门冻结 | 需要兼容完整 scheduler 配置 |
| `BBTCO_MAIN_WITH_OPTIONS(expr)` | 同上，并用 `RuntimeOptions` 值在 Start 前配置 worker 数、默认栈与栈预算 | 多尺寸栈或非默认 worker 数 |
| `g_scheduler->Start(opt)` | runtime 内部使用的启动入口；成功后再调用抛 `std::logic_error`。应用不直接调用，由 `BBTCO_MAIN*` 代劳 | 仅测试/内部 |
| `g_scheduler->LoopOnce()` | 单次调度循环（仅 `NO_LOOP` 模式，用于手动驱动/测试） | 手动模式循环调用 |
| `g_scheduler->IsInitialized()` | 运行时是否已完成初始化（进程寿命内恒为 true） | 注册任务前检查 |
| `ExternalContext.hpp` / `ExternalSync.hpp` | 外部执行体归属、提交、等待与共享四类同步原语（详见 §15） | 可选引入，核心零脚本依赖 |
