# 运行时术语表

| 推荐用词 | 英文 | 含义与易混点 |
| --- | --- | --- |
| 运行时 | runtime | 本库在进程内调度协程、驱动事件和等待的设施。「运行时已启动」描述进程状态；`g_scheduler->IsInitialized()` 不判断当前调用者是谁。 |
| 受管协程 | managed coroutine | 由本库调度的有栈协程，例如 `bbtco_main()` 对应的主协程。协程挂起后仍是同一个协程，恢复时却可能换工作线程。 |
| 受管协程上下文 | managed coroutine context | 指调用点此刻正在受管协程中执行。应用代码可用 `IsInCoroutineContext()`。不写「协程受控上下文」，也不把「在工作线程上」当作同义词。 |
| 协程调度许可 | coroutine scheduling permit | 线程级许可，表示该工作线程可以调度协程（`LocalThread` 登记），不等于此刻正在受管协程中执行。判断调用点是否在受管协程中用 `IsInCoroutineContext()`，不用许可。 |
| 原生线程 | native thread | 操作系统调度的线程。工作线程也是原生线程：执行协程体时有受管协程上下文，回到调度循环后则没有。 |
| 原生回调 | native callback | 本文档指直接在受管协程外执行的回调，例如 `bbtco_main_thread_hook()`。是否为原生回调取决于执行位置，不取决于谁登记它；在受管协程中同步调用的回调仍在该协程中。 |
| 外部执行体 | external execution context | 遵循返回式执行契约、不向 `StackPool` 借用原生协程栈的非有栈受调度任务（如脚本协程）。它复用 `Coroutine` 的调度 ID、CFS 队列与单等待位，但在其切片内 `IsInCoroutineContext()` 为假、`GetLocalCoroutineId()` 返回 `0`，不可调用仅限有栈协程的挂起接口。 |
| 固定 Worker | fixed worker | 外部执行体可选的硬线程归属约束（`ExternalPlacement::FixedWorker`）。通过与退役互斥的归属凭证绑定已登记活动 Worker，使该执行体的首次初始化、每次恢复、交付与终态销毁均在同一 OS 线程串行执行，且在归属解除与在途任务排空前不参与窃取与缩容退役。 |

**要求调用者在受管协程中的 API，前置条件写「仅限受管协程」**，不写「需要运行时」。例如，`BBTCO_MAIN_WITH_HOOK()` 启动运行时后，先在原生主线程调用 `bbtco_main_thread_hook()`，再在受管协程中执行 `bbtco_main()`。两处的运行时都已启动，但只有后者可以调用 `bbtco_sleep` 等挂起原语。`bbt_co_await` 只标记调用，不检查当前环境。

运行时内部的挂起登记回调是一个特例：`Context::Resume()` 在工作线程栈上执行该回调时，仍可能查到让出的协程 ID。此时非零 ID 不是允许回调挂起的凭据。

具体签名和失败行为见 [API 参考](api-reference.md)；执行模型以[核心运行时契约](../architecture/core-runtime-contract.md)为准。
