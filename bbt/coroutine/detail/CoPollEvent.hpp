/**
 * @file CoPollEvent.hpp
 * @brief 一次协程等待的事件对象：阶段状态机、fd 代际/waiter 注册表与 close 线性化。
 */
#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <bbt/core/Attribute.hpp>
#include <bbt/pollevent/Event.hpp>
#include <bbt/coroutine/detail/Define.hpp>
#include <bbt/coroutine/sync/CoEventValue.hpp>

namespace bbt::co::detail {

/**
 * CoroutineEvent：一次等待的生命周期（CAS 无互斥锁）。
 *
 * 注册 → 就绪/超时/自定义唤醒/对端关闭 → 单次完成；或 UnRegist 取消。
 * 重复 Trigger 只有第一次有效。析构把底层 Event 交 DeferDestroyEvent，由 PollOnce 线程回收；
 * CoPollEvent 自身可在任意线程析构。
 *
 * 内部阶段见 CoPollEventPhase；GetStatus() 是对外粗映射
 * （PENDING→POLLEVENT_TRIGGER，CANCELLED→POLLEVENT_CANNEL，拼写沿用现有公开枚举）。
 * IPollEvent 是未接入遗留接口，本类型不实现它。
 *
 * FINAL / CANCELLED 不可复用。关闭对端 fd 走底层 READABLE/CLOSE，不是独立阶段。
 */
class CoPollEvent : public std::enable_shared_from_this<CoPollEvent> {
public:
    friend class CoPoller;
    typedef std::shared_ptr<CoPollEvent> SPtr;
    using OnInterrupt = std::function<bool(short)>;

    /**
     * @brief 建立一次等待的事件对象；cb 不能为空（构造期断言），仅在事件完成时调用（含 Trigger(POLL_EVENT_CANCELLED)），UnRegist 不回调。
     */
    static SPtr Create(CoroutineId id, const CoPollEventCallback& cb);

    /**
     * 由 Create 或带登记信息的派生事件以 shared_ptr 构造。
     */
    CoPollEvent(CoroutineId id, CoPollEventCallback cb, OnInterrupt on_interrupt = {});
    ~CoPollEvent();

    /**
     * 监听事件位（EventOpt 口径）→ PollEventType 位；绑过自定义 key 时额外置 POLL_EVENT_CUSTOM。
     */
    int GetEvent() const;
    bool IsListening() const;
    bool IsFinal() const;
    CoPollEventStatus GetStatus() const;
    CoPollEventId GetId() const;
    bbt::pollevent::evutil_socket_t GetFd() const;
    int64_t GetTimeout() const;

    /**
     * 已配置 fd/timer 源；即使 close 先胜而未创建 Event，也保留此标记。
     */
    bool HasPollerSource() const noexcept { return m_timeout >= 0; }

    /**
     * 登记时采样的 fd 代际；非 fd 事件时为 0。
     * 该值在 InitFdEvent 建立等待时采样（establish-epoch），_TrackWaiter
     * 与恢复路径都以它作为「本次等待所针对的 fd 代际」基线。
     */
    uint64_t GetWaitEpoch() const noexcept { return m_wait_epoch; }

    /**
     * 首胜 Notify 携带的内联载荷（带参等待）。载荷归属本事件，也就归属
     * 这一轮等待，因此下一轮等待不会覆写上一轮尚未取走的结果。
     * 并发约定：所有读写都在拥有本事件的 CoWaiter::m_notify_mutex 临界区
     * 内完成，故本类型不再自带锁。
     */
    void SetNotifyValue(const bbt::co::CoEventValue& value) { m_notify_value = value; }

    bbt::co::CoEventValue GetNotifyValue() const { return m_notify_value; }

    /**
     * 绑 fd、事件位与超时；锁内采样 fd 代际作为本次等待基线（m_wait_epoch）。若此刻 fd 已
     * 处于 closing，则把 POLL_EVENT_CLOSED 锁存为首胜结果并返回 0——建立成功但结果已定。
     * 非 INITED、timeout<0 或重复调用返回 -1。
     */
    int InitFdEvent(bbt::pollevent::evutil_socket_t fd, short events, int timeout);

    /**
     * 绑自定义 key，唤醒由 NotifyCustomEvent/NotifyCancelEvent 触发；重复绑定或非 INITED 返回 -1。
     */
    int InitCustomEvent(int key, void* args);

    /**
     * 注册、触发、反注册都是线程安全的，可在任意线程执行。
     * Trigger：INITED/ARMING/ARMED 把触发掩码写进 PENDING（首胜，返回 0）；PARKED 由调用线程
     * 就地推进到 TRIGGERING 并执行 _Complete；终态或竞争失败返回 -1。
     * Regist：纯 custom 直接 INITED→ARMED；有底层事件时经 ARMING，失败返回 -1；已 PENDING
     * 返回 0。发现 fd 已换代则拒绝登记，以 POLL_EVENT_CLOSED 自触后仍返回 0。
     * UnRegist：INITED/ARMING/ARMED/PARKED → CANCELLED 返回 0，已是终态返回 -1。
     * CommitPark：Context 已切回 Processer 的提交边界；ARMED→PARKED 返回 false（等触发方
     * 完成），PENDING（触发已先胜）→TRIGGERING 就地完成并返回 true。
     */
    int Trigger(short trigger_events);

    /**
     * @brief 同步原语锁内竞争 CUSTOM 首胜，已挂起的胜者由通知 guard 在锁外完成。
     */
    int TriggerCustom();

    /**
     * 超时或取消须先通过操作所属原语的仲裁，才可竞争事件首胜。
     */
    void Interrupt(short events);

    int Regist();
    int UnRegist();
    bool CommitPark();

    /**
     * @brief fd 当前代际（epoch 校验）
     *
     * 每次 BeginFdClose 推进 +1；waiter 在登记时锁内采样
     * m_wait_epoch，恢复后与当前值比对即可识别 close+reuse。
     * fd 无记录时返回 0（等价于初始代际）。
     */
    static uint64_t FdEpoch(bbt::pollevent::evutil_socket_t fd);

    /**
     * 测试探针：fd 上当前登记的活跃 waiter 数（锁内统计未过期项）；
     * 无槽位返回 0。仅用于测试同步，不参与协议判定。
     */
    static size_t FdWaiterCount(bbt::pollevent::evutil_socket_t fd);

    /**
     * @brief close 线性化协议：close 前调用，锁内 claim+代际推进+摘 waiter
     *
     * WHY: Linux 下 close(fd) 会把 epoll 关注项静默移除，不产生任何事件，
     * 等待该 fd 的协程将永久挂起。本函数必须在底层 close(fd) 之前
     * 调用：同一临界区内完成代际推进 + closing 置位 + 摘走全部旧 waiter，
     * 保证 close/代际/waiter 摘除在同一线性化点内完成。此后登记的同号 fd
     * waiter 记新一代际、不被本批唤醒误伤。旧 waiter 统一
     * Trigger(POLL_EVENT_CLOSED)；正常事件已就绪但尚未恢复的协程不在本
     * 表内，由恢复后 epoch 比对兜底。
     *
     * 返回 true 表示本调用方获得 close 权（须继续执行底层 close 并随后
     * 调用 EndFdClose）；false 表示该 fd 已被其它线程 claim——此时不得
     * 再对同一数字 fd 发起底层 close（claim 方完成后 fd 号可能已被复用，
     * 第二次 close 会误关新对象），调用方应经 WaitFdCloseReady 等待
     * claim 方收尾后返回 EBADF。
     *
     * 准备分配失败可抛 std::bad_alloc，但尚未推进 epoch、发布 closing 或摘除
     * waiter。Hook_Close 仅在此无副作用的准备失败后有界再准备一次；不重试 syscall。
     * 期间到达的同号 fd waiter 会观察到 closing/新 epoch，不被本批误摘。
     */
    static bool BeginFdClose(bbt::pollevent::evutil_socket_t fd);

    /**
     * @brief BeginFdClose 的收尾：底层 close 已返回后调用，解除 closing 标记。
     * 必须在同一线程、紧接底层 close 之后调用，无论成功或失败。
     */
    static void EndFdClose(bbt::pollevent::evutil_socket_t fd);

    /**
     * @brief 非 claim 方的有界等待（close 所有权协议）
     *
     * 仅当该 fd 正被其它线程 claim closing 时，以 1ms 粒度自旋等待其
     * EndFdClose（底层 close 已返回），最多 timeout_ms 毫秒，返回 true。
     * 无槽位或未在 closing 立即返回 true；等待超时返回 false。
     *
     * WHY 自旋而非 condition_variable：close 临界区仅含一个 syscall，窗口
     * 为微秒级；本函数只服务于「同一 fd 号并发重复 close」的罕见竞态路径，
     * 不值得为登记表引入 cv 依赖与唤醒开销。
     */
    static bool WaitFdCloseReady(bbt::pollevent::evutil_socket_t fd, int timeout_ms);

    /**
     * 测试探针：fd 槽位当前是否处于 closing（claim 方底层 close 未返回）。
     * 仅用于测试同步，不参与协议判定。
     */
    static bool FdIsClosing(bbt::pollevent::evutil_socket_t fd);

protected:
    int _RegistFdEvent();
    int _CannelAllFdEvent();
    int _Complete(short trigger_events);
    static CoPollEventId _GenerateId();

private:
    friend class DriverWakeDeferral;
    int _Trigger(short trigger_events, bool defer_completion);
    void _FinishTrigger(short trigger_events) noexcept;
    int _Regist();
    void _RecordRegistration() noexcept;
    void _RetireActiveStat() noexcept;

    CoroutineId m_co_id{0};
    std::shared_ptr<bbt::pollevent::Event> m_event{nullptr};
    bbt::pollevent::evutil_socket_t m_fd{-1};
    short m_listen_events{0};
    int m_timeout{-1};
    bool m_has_custom_event{false};
    int m_custom_key{-1};
    CoPollEventId m_event_id{BBT_COROUTINE_INVALID_COPOLLEVENT_ID};

    CoPollEventCallback m_onevent_callback;
    const OnInterrupt m_on_interrupt;
    std::atomic<uint64_t> m_state{PackCoPollEventState(CoPollEventPhase::INITED)};
    std::atomic<uint8_t> m_stats_flags{0};

    /**
     * 仅由赢得 PARKED → TRIGGERING 的线程串入锁外完成队列。
     */
    SPtr m_next_completion;

    /**
     * fd → 活跃等待事件注册表 + fd 代际
     * FdSlot::closing：BeginFdClose 已摘表、底层 close 尚未返回期间的标记；
     * 此窗口内到达的同号 waiter 不登记，由 Regist 尾部以 POLL_EVENT_CLOSED 自触。
     * FdSlot::epoch：建立等待（InitFdEvent）时锁内采样为 m_wait_epoch 基线；
     * 只要 BeginFdClose 推进过（无论 close 是否已返回），登记即拒绝。
     * 槽位持久性：epoch>0 的槽位永不擦除——FdEpoch 对缺席槽位返回 0，
     * 会把它与「从未 close 过」的首代 fd 别名，丢失 epoch 校验能力。
     * 仅 epoch==0 且无 waiter 才摘除。
     */
    struct FdSlot {
        uint64_t epoch{0};
        bool closing{false};
        std::vector<std::weak_ptr<CoPollEvent>> waiters;
    };

    using FdSlots = std::unordered_map<bbt::pollevent::evutil_socket_t, FdSlot>;

    /**
     * fd→epoch/waiter 注册表与它的互斥量：worker / poller 在进程寿命内持续
     * 可达，故与 Scheduler 等五个单例同一策略——进程寿命持有、不在静态
     * 退出期析构（只泄漏，退出由 OS 回收）。函数局部静态定义见 .cc，
     * 避免动态初始化顺序问题。
     */
    static std::mutex& _WaitersMtx();
    static FdSlots& _Slots();

    /**
     * _TrackWaiter 返回 false 表示登记时 fd 已 closing，或建立等待
     * （InitFdEvent）至今 epoch 已推进——说明底层 asio wait 绑定的 fd 对象
     * 已死亡/换代，不可等待（由 Regist 以 POLL_EVENT_CLOSED 自触）。
     * 补充：InitFdEvent 在 establish 采样时若已观察到 closing，会直接
     * 把事件锁存为 PENDING(CLOSED)，根本走不到本登记判定——本函数只管
     * 「establish 之后才发生 close」的残留窗口。
     */
    bool _TrackWaiter();
    void _UntrackWaiter();

    /**
     * 本轮首胜 Notify 的载荷（见 SetNotifyValue/GetNotifyValue 的并发约定）
     */
    bbt::co::CoEventValue m_notify_value{};

    /**
     * 建立等待时（InitFdEvent）锁内采样的 fd 代际基线（establish-epoch）；
     * _TrackWaiter 据此判定建立窗口内是否发生过 close，恢复路径据此与
     * FdEpoch 比对识别挂起期间的 close+reuse。注意「establish 时已在
     * closing」不依赖本字段——InitFdEvent 已把该情形锁存为
     * PENDING(CLOSED)，见 .cc establish_closing 注释。
     */
    uint64_t m_wait_epoch{0};
};

} // namespace bbt::co::detail
