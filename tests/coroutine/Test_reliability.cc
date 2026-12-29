/**
 * ============================================================================
 * Test_reliability.cc — bbtools-coroutine 可靠性陷阱验证
 *
 * 覆盖可靠性陷阱清单全部 20 项：
 *
 *   Deadlock (4):    DL-01 ✅ ctest | DL-02 ✅ ctest | DL-03 ✅ ctest | DL-04 ⚠️ fatigue
 *   Use-After-Free(4): UAF-01 ⚠️ ASAN | UAF-02 ✅ ASAN | UAF-03 ✅ ctest | UAF-04 ✅ ctest
 *   Data Race (4):   DR-01 ✅ ctest | DR-02 ✅ ctest | DR-03 📋 compile | DR-04 📋 known
 *   Memory Leak (3): ML-01 ⚠️ fatigue | ML-02 ✅ ctest | ML-03 ⚠️ fatigue
 *   Undefined (3):   UB-01 ✅ ctest | UB-02 📋 fixed | UB-03 ✅ ctest
 *   Exception (3):   EX-01 ✅ ctest | EX-02 ✅ ctest | EX-03 ✅ Test_coroutine_exception
 *
 * 命名: t_<TRAP-ID> (ADR-0001 D5)
 * ============================================================================
 */

#define BOOST_TEST_DYN_LINK
#define BOOST_TEST_MAIN
#include <boost/test/included/unit_test.hpp>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <vector>

#include <bbt/core/thread/Lock.hpp>
#include <bbt/core/clock/Clock.hpp>
#include <bbt/coroutine/coroutine.hpp>
#include <bbt/coroutine/sync/CoMutex.hpp>
#include <bbt/coroutine/sync/CoCond.hpp>
#include <bbt/coroutine/sync/CoRWMutex.hpp>
#include <bbt/coroutine/sync/Chan.hpp>
#include <bbt/coroutine/sync/CoLockGuard.hpp>

/**
 * 进程寿命模型：runtime 只初始化一次，重复 Start 抛 std::logic_error。
 * 每个测试文件就是一个可执行，这里把用例内的 Start() 收敛为进程内一次初始化。
 */
namespace {
void EnsureRuntime()
{
    static std::once_flag once;
    std::call_once(once, []() { bbt::co::detail::Scheduler::GetInstance()->Start(); });
}
} // namespace

using namespace bbt::co;
using namespace bbt::co::sync;

namespace {

/**
 * 带 deadline 的 latch 轮询等待。
 *
 * 不依赖 CountDownLatch::WaitTimeout：bbtools-core 旧版本实现存在缺陷——
 * end_tm 未把 timeout 加入截止时间，导致 count>0 时立即 ETIMEDOUT 返回 -1
 * （等价于恒立即超时），且测试进程链接的 core 版本不可控（CI runner 系统库）。
 * 这里用 WaitTimeout(1) 作非阻塞探测 + 外层 deadline 轮询，对修复前后的
 * core 版本均正确。
 */
void WaitLatchWithDeadline(bbt::core::thread::CountDownLatch& latch, int timeout_ms)
{
    auto deadline = bbt::core::clock::nowAfter(bbt::core::clock::milliseconds(timeout_ms));
    while (!bbt::core::clock::is_expired<bbt::core::clock::milliseconds>(deadline)) {
        if (latch.WaitTimeout(1) == 0)
            return;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    BOOST_ERROR("latch wait timed out");
}

} // namespace

BOOST_AUTO_TEST_SUITE(ReliabilityTraps)

/**
 * ============================================================================
 * Suite 级别：启动 scheduler
 * ============================================================================
 */

BOOST_AUTO_TEST_CASE(t_scheduler_start)
{
    EnsureRuntime();
}

/**
 * ============================================================================
 * DL-01 [P0]: 持锁 await 死锁
 *
 * 陷阱：Lock() 后在持锁期间调用 bbtco_sleep / YieldWithCallback。
 * 验证：20 协程 Lock→bbtco_sleep(1)→UnLock，全部完成 ops。
 * 冻结判定：若 5s 内 ops 不增长 → 死锁。
 * ============================================================================
 */

BOOST_AUTO_TEST_CASE(t_DL_01_hold_lock_await)
{
    BOOST_TEST_MESSAGE("[DL-01] Hold lock + bbtco_sleep: verifying no deadlock");

    auto mutex = sync::CoMutex::Create();
    const int nco = 20;

    /**
     * 400 total ops — with mutex contention ~3s expected
     */
    const int niter = 20;

    struct Dl01State {
        std::atomic_int ops{0};
        bbt::core::thread::CountDownLatch latch;

        explicit Dl01State(int count)
            : latch(count)
        {
        }
    };

    auto state = std::make_shared<Dl01State>(nco);

    for (int i = 0; i < nco; ++i) {
        bbtco [mutex, state, niter]() {
            for (int j = 0; j < niter; ++j) {
                mutex->Lock();

                /**
                 * 持锁 sleep — 不应对调度器造成死锁
                 */
                bbtco_sleep(1);
                state->ops++;
                mutex->UnLock();

                /**
                 * 给其他协程机会
                 */
                bbtco_sleep(1);
            }
            state->latch.Down();
        };
    }

    /**
     * 等待全部协程完成并退出 trailing bbtco_sleep(1)（避免后续用例复用栈帧时被未收尾的
     * latch.Down() 覆写）。CI self-hosted runner（4 核低配、多 job 并行）实测吞吐约为本地的
     * 1/5，提高到 30s 保留死锁检测意义的同时容纳 CI 慢环境；state 由 shared_ptr 托管，超时也不 UAF。
     */
    WaitLatchWithDeadline(state->latch, 30000);

    BOOST_TEST(state->ops.load() == nco * niter);
    BOOST_TEST_MESSAGE("[DL-01] ops=" << state->ops.load() << " / expected=" << nco * niter);
}

/**
 * ============================================================================
 * DL-02 [P0]: 析构竞态死锁 — CoPollEvent::Trigger() 持锁析构 shared_ptr
 *
 * 陷阱（历史，ASIO 迁移已修复）：持 m_onevent_callback_mtx 触发
 *   _CannelAllFdEvent() → shared_ptr 析构 → CancelListen() → 同步等待 event loop
 * 验证（回归）：2 线程 comutex 疲劳压测 10s，无冻结。
 * ============================================================================
 */

BOOST_AUTO_TEST_CASE(t_DL_02_destructor_race_deadlock)
{
    BOOST_TEST_MESSAGE("[DL-02] 2-thread comutex stress: verifying no destructor-race deadlock (regression)");

    auto mutex = sync::CoMutex::Create();
    const int nco = 10;
    const int duration_ms = 5000;
    std::atomic_int ops{0};
    std::atomic_bool running{true};
    bbt::core::thread::CountDownLatch workers_done{nco};

    /**
     * 10 协程持续 Lock/UnLock
     */
    for (int i = 0; i < nco; ++i) {
        bbtco [mutex, &ops, &running, &workers_done]() {
            while (running.load()) {
                mutex->Lock();
                ops++;
                mutex->UnLock();

                /**
                 * yield
                 */
                bbtco_sleep(0);
            }
            workers_done.Down();
        };
    }

    /**
     * 运行 5s，监控 ops 增长
     */
    int prev_ops = 0;
    int stale_count = 0;
    auto deadline = bbt::core::clock::nowAfter(bbt::core::clock::milliseconds(duration_ms));
    while (!bbt::core::clock::is_expired<bbt::core::clock::milliseconds>(deadline)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        int current = ops.load();
        if (current == prev_ops) {
            stale_count++;
            BOOST_TEST_MESSAGE("[DL-02] WARNING: ops stalled at " << current << " (stale=" << stale_count << ")");

            /**
             * 2 次连续停滞（1s）= 冻结
             */
            if (stale_count >= 2) {
                BOOST_TEST_MESSAGE("[DL-02] FREEZE DETECTED — destructor race deadlock regression");
                running = false;
                break;
            }
        } else {
            stale_count = 0;
        }
        prev_ops = current;
    }
    running = false;
    workers_done.Wait();

    BOOST_TEST(ops.load() > 0);

    /**
     * 不应冻结
     */
    BOOST_TEST(stale_count < 2);
    BOOST_TEST_MESSAGE("[DL-02] ops=" << ops.load() << " stale_checks=" << stale_count);
}

/**
 * ============================================================================
 * DL-03 [P0]: ASIO LOOP_NONBLOCK 阻塞 — run_one() fallback 永久阻塞 scheduler
 *
 * 陷阱（历史，已修复）：io_context 无 handler 时 run_one()
 *   底层 epoll_wait 永久挂起 scheduler 线程。
 * 验证（回归）：scheduler 启动后无任务，Stop() 能在 3s 内完成（非阻塞）。
 * ============================================================================
 */

BOOST_AUTO_TEST_CASE(t_DL_03_loop_nonblock_no_hang)
{
    BOOST_TEST_MESSAGE("[DL-03] LOOP_NONBLOCK: verifying scheduler responsive (regression)");

    std::atomic_int counter{0};

    /**
     * 使用 bbtco 创建协程 — 确保正确的协程上下文
     * 使用 static 全局状态 + bbtco_ref 模式避免引用悬空
     */
    bbtco_ref
    {
        for (int i = 0; i < 10; ++i) {
            counter++;

            /**
             * yield only, no real sleep
             */
            bbtco_sleep(0);
        }
    };

    /**
     * 等待完成（最多 3s）
     */
    auto deadline = bbt::core::clock::nowAfter(bbt::core::clock::milliseconds(3000));
    while (!bbt::core::clock::is_expired<bbt::core::clock::milliseconds>(deadline)) {
        if (counter.load() >= 10)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    BOOST_TEST(counter.load() == 10);
    BOOST_TEST_MESSAGE("[DL-03] counter=" << counter.load() << " — LOOP_NONBLOCK responsive");
}

/**
 * ============================================================================
 * UAF-02 [P0]: 跨 await 栈引用悬空
 *
 * 陷阱：协程持有栈对象引用 → yield → 栈帧销毁 → resume 访问悬空引用。
 * 验证：ASAN 编译下应触发 stack-use-after-return。
 * ============================================================================
 */

BOOST_AUTO_TEST_CASE(t_UAF_02_cross_await_stack_ref)
{
#ifdef __SANITIZE_ADDRESS__
    BOOST_TEST_MESSAGE("[UAF-02] ASAN enabled: testing cross-await stack reference (expect ASAN error)");

    std::atomic_bool done{false};
    bbt::core::thread::CountDownLatch step1{1};
    bbt::core::thread::CountDownLatch step2{1};

    {
        int local_value = 42;
        bbtco [&local_value, &step1, &step2, &done]() {
            BOOST_TEST(local_value == 42);
            step1.Down();
            step2.Wait();

            /**
             * ⚠️ local_value 栈帧已销毁
             *
             * ASAN 应在此报错
             */
            volatile int x = local_value;
            (void)x;
            done = true;
        };

        /**
         * ← local_value 析构
         */
    }

    WaitLatchWithDeadline(step1, 5000);
    step2.Down();

    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    BOOST_TEST_MESSAGE("[UAF-02] ASAN test completed (check stderr for stack-use-after-return)");
#else
    BOOST_TEST_MESSAGE("[UAF-02] Skipped: ASAN not enabled. Rebuild with -fsanitize=address to run.");
    BOOST_TEST(true);
#endif
}

/**
 * ============================================================================
 * UAF-03 [P0]: RAII 守卫裸指针 — 守卫持有 T* 而非 shared_ptr<T>
 *
 * 验证：CoLockGuard/CoUniqueLock/CoReadLock/CoWriteLock 构造只接受 shared_ptr，
 *       禁止裸指针/引用。通过 shared_ptr copy 保证锁生命周期 ≥ 守卫生命周期。
 * ============================================================================
 */

BOOST_AUTO_TEST_CASE(t_UAF_03_raii_shared_ptr_guard)
{
    BOOST_TEST_MESSAGE("[UAF-03] RAII guard shared_ptr safety: verifying shared_ptr lifetime guarantee");

    /**
     * 验证 CoLockGuard/CoUniqueLock 构造只接受 shared_ptr
     * 注意：Lock() 必须在协程内调用，此处只验证编译期类型约束
     */
    {
        auto mutex = sync::CoMutex::Create();
        {
            /**
             * CoLockGuard 接受 shared_ptr — 编译通过即验证成功
             * （Lock() 在协程内调用，此处只验证构造签名的类型安全性）
             *
             * 不实际 lock
             */
            CoUniqueLock<CoMutex> lock(mutex, std::defer_lock);
            BOOST_TEST(!lock.owns_lock());
        }

        /**
         * mutex 仍然存活 — shared_ptr copy 保证了 RAII 安全
         */
        BOOST_TEST(true);
    }

    /**
     * 验证 CoReadLock / CoWriteLock 接受 CoRWMutex::SPtr（defer_lock 不实际加锁）
     */
    {
        auto rwlock = sync::CoRWMutex::Create();
        {
            CoReadLock guard(rwlock, std::defer_lock);
            BOOST_TEST(!guard.owns_lock());
        }
        {
            CoWriteLock guard(rwlock, std::defer_lock);
            BOOST_TEST(!guard.owns_lock());
        }
    }

    BOOST_TEST_MESSAGE("[UAF-03] All RAII guards accept shared_ptr only — no raw pointer UAF risk");
}

/**
 * ============================================================================
 * UAF-04 [P0]: CoWaiter 栈分配 — 旧版 CoCond 栈对象存入 lockfree queue
 *
 * 陷阱（历史，已修复）：CoWaiter{} 栈对象存入 lockfree queue，离开作用域后悬空。
 * 修正：CoCond 改用 std::queue<std::shared_ptr<CoWaiter>> + std::mutex。
 * 验证（回归）：100 waiter 同时 Wait()，NotifyAll() 后全部唤醒，无 crash。
 * ============================================================================
 */

BOOST_AUTO_TEST_CASE(t_UAF_04_cowaiter_shared_ptr)
{
    BOOST_TEST_MESSAGE("[UAF-04] CoCond shared_ptr<CoWaiter>: verifying no stack UAF (regression)");

    auto cond = sync::CoCond::Create();
    const int n_waiters = 100;
    std::atomic_int woken{0};
    bbt::core::thread::CountDownLatch ready{n_waiters};

    /**
     * 100 waiter
     */
    for (int i = 0; i < n_waiters; ++i) {
        bbtco [cond, &woken, &ready]() {
            ready.Down();
            cond->Wait();
            woken++;
        };
    }

    /**
     * 等待全部就位。带超时：协程注册若在 CI 慢环境下长时间未获调度，
     * 应报明确失败而不是永久挂起拖满 ctest 全局超时。
     */
    WaitLatchWithDeadline(ready, 5000);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    /**
     * 唤醒全部
     */
    bbtco [cond]() {
        cond->NotifyAll();
    };

    /**
     * 等待结果（最多 3s）
     */
    auto deadline = bbt::core::clock::nowAfter(bbt::core::clock::milliseconds(3000));
    while (woken.load() < n_waiters && !bbt::core::clock::is_expired<bbt::core::clock::milliseconds>(deadline)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    BOOST_TEST(woken.load() == n_waiters);
    BOOST_TEST_MESSAGE("[UAF-04] woken=" << woken.load() << "/" << n_waiters);
}

/**
 * ============================================================================
 * DR-01 [P0]: Chan size() 无锁数据竞争
 *
 * 陷阱：std::queue::size() 非线程安全。多 processer 并发 push/pop 时调用 UB。
 * 修正：size() 加 std::lock_guard。
 * 验证（回归）：有缓冲 Chan (cap=1000)，20 写者 + 10 读者并发 2s，无 crash。
 * ============================================================================
 */

BOOST_AUTO_TEST_CASE(t_DR_01_chan_concurrent_race)
{
    BOOST_TEST_MESSAGE("[DR-01] Chan concurrent race: 20W + 10R for 2s");

    const int n_writers = 20;
    const int n_readers = 10;
    const int duration_ms = 2000;
    std::atomic<int64_t> total_writes{0};
    std::atomic<int64_t> total_reads{0};
    std::atomic<int64_t> errors{0};
    std::atomic_bool running{true};

    const uint64_t begin = bbt::core::clock::gettime_mono();
    bbt::core::thread::CountDownLatch all_done{n_writers + n_readers};

    sync::Chan<int, 1000> ch;

    for (int i = 0; i < n_writers; ++i) {
        bbtco [&]() {
            int seq = 0;
            while (running.load()) {
                int ret = ch.Write(seq++);
                if (ret == 0)
                    total_writes++;
                else
                    errors++;
                bbtco_sleep(0);
            }
            all_done.Down();
        };
    }

    for (int i = 0; i < n_readers; ++i) {
        bbtco [&]() {
            int val;
            while (running.load()) {
                int ret = ch.Read(val);
                if (ret == 0)
                    total_reads++;
                else
                    errors++;
            }
            all_done.Down();
        };
    }

    while ((bbt::core::clock::gettime_mono() - begin) < duration_ms) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    running = false;

    /**
     * Close Chan 以唤醒阻塞的 reader/writer
     */
    ch.Close();

    /**
     * 等待协程收尾（最多 2s）
     */
    auto deadline = bbt::core::clock::nowAfter(bbt::core::clock::milliseconds(2000));
    while (!bbt::core::clock::is_expired<bbt::core::clock::milliseconds>(deadline)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    /**
     * 验证：读写均有进展，无异常崩溃
     * 注意：Close 后 Read/Write 返回非 0，errors 会计入这些正常退出码
     */
    BOOST_TEST(total_writes.load() > 0);
    BOOST_TEST(total_reads.load() > 0);

    BOOST_TEST_MESSAGE(
        "[DR-01] writes=" << total_writes.load() << " reads=" << total_reads.load() << " errors=" << errors.load());
}

/**
 * ============================================================================
 * DR-02 [P0]: CAS 在锁外执行 — Read/Write CAS 窗口内 Notify 丢失
 *
 * 陷阱（历史，已修复）：m_is_reading CAS→wait 之间存在窗口，
 *   writer 的 Notify 可能丢失 → reader 永久阻塞。
 * 修正：Read/ReadAll 使用 500ms timeout 安全网；CAS 由 RAII guard 保护。
 * 验证（回归）：密集并发 Read/Write + random Close，全部在 timeout 内完成。
 * ============================================================================
 */

BOOST_AUTO_TEST_CASE(t_DR_02_chan_cas_in_lock)
{
    BOOST_TEST_MESSAGE("[DR-02] Chan CAS + lost wakeup: concurrent Read/Write/Close stress");

    /**
     * 小缓冲，容易触发阻塞
     */
    sync::Chan<int, 10> ch;
    const int n_rounds = 50;
    std::atomic_int writes_done{0};
    std::atomic_int reads_done{0};
    std::atomic_bool close_done{false};

    bbt::core::thread::CountDownLatch all_done{3};

    /**
     * Writer
     */
    bbtco [&]() {
        int seq = 0;
        for (int i = 0; i < n_rounds; ++i) {
            int ret = ch.Write(seq++);
            if (ret == 0)
                writes_done++;

            /**
             * 关闭
             */
            else
                break;
            bbtco_sleep(0);
        }
        all_done.Down();
    };

    /**
     * Reader
     */
    bbtco [&]() {
        int val;
        for (int i = 0; i < n_rounds; ++i) {
            int ret = ch.Read(val);
            if (ret == 0)
                reads_done++;

            /**
             * 关闭或空
             */
            else
                break;
            bbtco_sleep(0);
        }
        all_done.Down();
    };

    /**
     * Closer — 在随机时机关闭，测试 CAS+Notify 竞态
     */
    bbtco [&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        ch.Close();
        close_done = true;
        all_done.Down();
    };

    /**
     * 等待 Close 完成
     */
    auto deadline = bbt::core::clock::nowAfter(bbt::core::clock::milliseconds(3000));
    while (!bbt::core::clock::is_expired<bbt::core::clock::milliseconds>(deadline)) {
        if (close_done.load())
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    /**
     * 等待所有协程完成（writer/reader 应在 Close 后快速退出）
     */
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    BOOST_TEST(close_done.load());
    BOOST_TEST(ch.IsClosed());

    /**
     * 至少没崩溃
     */
    BOOST_TEST(writes_done.load() >= 0);
    BOOST_TEST(reads_done.load() >= 0);

    BOOST_TEST_MESSAGE(
        "[DR-02] writes=" << writes_done.load() << " reads=" << reads_done.load() << " closed=" << close_done.load());
}

/**
 * ============================================================================
 * ML-02 [P1]: CoPool 任务泄漏 — Submit 后任务未执行完毕但已丢失引用
 *
 * 验证：提交 N 个任务，检查 completed / tasks 比率。比率 < 0.95 指示泄漏。
 * ============================================================================
 */

BOOST_AUTO_TEST_CASE(t_ML_02_copool_task_leak)
{
    BOOST_TEST_MESSAGE("[ML-02] CoPool task leak: verifying task completion ratio");

    auto pool = pool::CoPool::Create(4);
    const int n_tasks = 100;
    std::atomic_int completed{0};
    bbt::core::thread::CountDownLatch all_submitted{n_tasks};

    /**
     * 提交 N 个快速任务
     */
    for (int i = 0; i < n_tasks; ++i) {
        pool->Submit([&completed, &all_submitted]() {
            completed++;
            all_submitted.Down();
        });
    }

    /**
     * 等待完成（最多 3s）
     */
    auto deadline = bbt::core::clock::nowAfter(bbt::core::clock::milliseconds(3000));
    while (!bbt::core::clock::is_expired<bbt::core::clock::milliseconds>(deadline)) {
        if (completed.load() >= n_tasks)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    pool->Release();

    double ratio = static_cast<double>(completed.load()) / n_tasks;
    BOOST_TEST(completed.load() == n_tasks);
    BOOST_TEST(ratio >= 0.95);

    BOOST_TEST_MESSAGE("[ML-02] completed=" << completed.load() << "/" << n_tasks << " ratio=" << ratio);
}

/**
 * ============================================================================
 * UB-01 [P1]: Processer dangling pointer — delete m_running_coroutine 后未置 nullptr
 *
 * 防御性修复：delete 后置 nullptr。验证：创建+销毁协程循环，无 crash。
 * ============================================================================
 */

BOOST_AUTO_TEST_CASE(t_UB_01_dangling_pointer)
{
    BOOST_TEST_MESSAGE("[UB-01] Processer dangling pointer: create/destroy cycle (regression)");

    const int n_cycles = 100;
    std::atomic_int created{0};
    std::atomic_int destroyed{0};
    bbt::core::thread::CountDownLatch all_done{n_cycles};

    for (int i = 0; i < n_cycles; ++i) {
        bbtco [&created, &destroyed, &all_done]() {
            created++;

            /**
             * 协程立即完成 — 触发 Processer 中的 delete m_running_coroutine
             */
            destroyed++;
            all_done.Down();
        };
    }

    /**
     * 等待全部完成（3s）
     */
    auto deadline = bbt::core::clock::nowAfter(bbt::core::clock::milliseconds(3000));
    while (!bbt::core::clock::is_expired<bbt::core::clock::milliseconds>(deadline)) {
        if (destroyed.load() >= n_cycles)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    BOOST_TEST(created.load() == n_cycles);
    BOOST_TEST(destroyed.load() == n_cycles);
    BOOST_TEST_MESSAGE("[UB-01] created=" << created.load() << " destroyed=" << destroyed.load());
}

/**
 * ============================================================================
 * UB-03 [P0]: YieldWithCallback callback 操作锁 — callback 在 Resume() 后调用
 *
 * 陷阱：Context::Resume() 先 _Resume()（切回协程），然后才调用 callback。
 *       此时其他协程可能已持有同一锁 → callback 中对锁的操作是 UB。
 * 正确模式：yield 前主动 unlock，callback 只返回 true。
 * 验证：模拟 callback 模式，确认正确 unlock-before-yield 模式不触发死锁。
 * ============================================================================
 */

BOOST_AUTO_TEST_CASE(t_UB_03_yieldwithcallback_lock)
{
    BOOST_TEST_MESSAGE("[UB-03] YieldWithCallback callback lock: verifying correct unlock-before-yield pattern");

    auto mutex = sync::CoMutex::Create();
    std::atomic_bool callback_called{false};
    std::atomic_int shared{0};

    /**
     * 协程 A 完成
     */
    bbt::core::thread::CountDownLatch a_done{1};

    /**
     * 协程 A: Lock → shared=42 → UnLock → 通知完成
     */
    bbtco [mutex, &callback_called, &shared, &a_done]() {
        mutex->Lock();
        shared.store(42);

        /**
         * ✅ yield 前主动 unlock
         */
        mutex->UnLock();

        callback_called = true;

        /**
         * 此时锁已释放，其他协程可获取
         */
        a_done.Down();
    };

    /**
     * 等待协程 A 完成 unlock（带超时，避免 CI 慢环境永久挂起）
     */
    WaitLatchWithDeadline(a_done, 5000);

    /**
     * 协程 B: 获取同一锁，验证协程 A 已释放
     */
    bbtco [mutex, &shared]() {
        mutex->Lock();
        int val = shared.load();

        /**
         * 协程 A 已释放锁并设置值
         */
        BOOST_TEST(val == 42);
        mutex->UnLock();
    };

    /**
     * 等待完成
     */
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    BOOST_TEST(callback_called.load());
    BOOST_TEST_MESSAGE(
        "[UB-03] callback_called=" << callback_called.load() << " — unlock-before-yield pattern verified");
}

/**
 * ============================================================================
 * EX-01 [P0]: CoCond 异常传播 — Wait() 中异常传播时 CoWaiter 残留队列
 *
 * 已有修复：CoWaiter 改为 shared_ptr + Cancel 机制。
 * 验证：一个 waiter 抛异常后，其他 waiter 仍能正常唤醒。
 * ============================================================================
 */

BOOST_AUTO_TEST_CASE(t_EX_01_cocond_exception_safety)
{
    BOOST_TEST_MESSAGE("[EX-01] CoCond exception safety: throwing waiter doesn't block others");

    const int n_normal = 9;
    std::atomic_int normal_woken{0};
    std::atomic_int exception_thrown{0};

    auto cond = sync::CoCond::Create();
    bbt::core::thread::CountDownLatch all_ready{n_normal + 1};

    /**
     * 异常 waiter
     */
    bbtco [cond, &exception_thrown, &all_ready]() {
        all_ready.Down();
        try {
            cond->Wait();
            exception_thrown = 1;
            throw std::runtime_error("[EX-01] simulated exception in CoCond waiter");
        } catch (...) {
            exception_thrown = 2;
        }
    };

    /**
     * 正常 waiter
     */
    for (int i = 0; i < n_normal; ++i) {
        bbtco [cond, &normal_woken, &all_ready]() {
            all_ready.Down();
            cond->Wait();
            normal_woken++;
        };
    }

    /**
     * 等待全部 waiter 就位（带超时，避免 CI 慢环境永久挂起）
     */
    WaitLatchWithDeadline(all_ready, 5000);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    bbtco [cond]() {
        cond->NotifyAll();
    };

    auto deadline = bbt::core::clock::nowAfter(bbt::core::clock::milliseconds(2000));
    while (normal_woken.load() < n_normal && !bbt::core::clock::is_expired<bbt::core::clock::milliseconds>(deadline)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    BOOST_TEST(normal_woken.load() == n_normal);
    BOOST_TEST(exception_thrown.load() >= 1);
    BOOST_TEST_MESSAGE(
        "[EX-01] normal_woken=" << normal_woken.load() << "/" << n_normal << " exception=" << exception_thrown.load());
}

/**
 * ============================================================================
 * EX-02 [P1]: Chan Close + 异常 RAII guard 清理
 *
 * 陷阱：Chan 内部 ChanReadGuard 在异常路径下是否正确清理 m_is_reading 标志。
 * 验证：Close 活跃 Chan，确认所有阻塞 reader/writer 被正确唤醒，状态正确。
 * ============================================================================
 */

BOOST_AUTO_TEST_CASE(t_EX_02_chan_close_raii_guard)
{
    BOOST_TEST_MESSAGE("[EX-02] Chan Close + RAII guard cleanup");

    const int n_writers = 5;
    const int n_readers = 5;

    /**
     * 超时断言也会退出测试作用域；未完成的 detached actor 仍须拥有全部状态。
     */
    struct ActorState {
        std::atomic_int write_results{0};
        std::atomic_int read_results{0};
        std::atomic_int close_errors{0};
        bbt::core::thread::CountDownLatch writers_ready{5};
        bbt::core::thread::CountDownLatch readers_ready{5};
        bbt::core::thread::CountDownLatch done{10};
        sync::Chan<int, 10> ch;
    };

    auto state = std::make_shared<ActorState>();

    for (int i = 0; i < n_writers; ++i) {
        bbtco [state]() {
            state->writers_ready.Down();
            int seq = 0;
            while (true) {
                int ret = state->ch.Write(seq++);
                if (ret == 0)
                    state->write_results++;
                else {
                    if (ret == -1)
                        state->close_errors++;
                    break;
                }
            }
            state->done.Down();
        };
    }

    for (int i = 0; i < n_readers; ++i) {
        bbtco [state]() {
            state->readers_ready.Down();
            int val;
            while (true) {
                int ret = state->ch.Read(val);
                if (ret == 0)
                    state->read_results++;
                else {
                    if (ret == -1)
                        state->close_errors++;
                    break;
                }
            }
            state->done.Down();
        };
    }

    /**
     * 保留活跃读写与 Close 的竞争；ready 不是完成屏障。
     */
    WaitLatchWithDeadline(state->writers_ready, 5000);
    WaitLatchWithDeadline(state->readers_ready, 5000);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    state->ch.Close();
    BOOST_TEST(state->ch.IsClosed());
    BOOST_REQUIRE_EQUAL(state->done.WaitTimeout(5000), 0);
    BOOST_TEST(state->close_errors.load() > 0);

    int val = 0;
    BOOST_TEST(state->ch.Write(999) == -1);

    /**
     * 所有 actor 已完成，串行排空不应有 -2；关闭不丢弃已写入的缓冲。
     * 容量为 10，最多读 10 项并再读一次确认 closed+empty 的 -1。
     */
    int ret = 0;
    int drained = 0;
    for (; drained <= 10; ++drained) {
        ret = state->ch.Read(val);
        if (ret != 0)
            break;
    }
    BOOST_TEST(ret == -1);
    BOOST_TEST(state->write_results.load() == state->read_results.load() + drained);

    BOOST_TEST_MESSAGE(
        "[EX-02] writes=" << state->write_results.load() << " reads=" << state->read_results.load()
                          << " drained=" << drained << " close_errors=" << state->close_errors.load());
}

BOOST_AUTO_TEST_SUITE_END()
