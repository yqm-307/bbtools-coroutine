#include <atomic>
#include <cerrno>
#include <cstdio>
#include <mutex>
#include <system_error>
#include <unordered_map>
#include <boost/asio.hpp>
#include <bbt/core/Sanitizer.hpp>
#include <bbt/pollevent/Event.hpp>
#include <bbt/pollevent/detail/EventBase.hpp>
#include <bbt/core/clock/Clock.hpp>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <thread>
#include <vector>
#endif

#ifdef BBT_TSAN_ENABLED
#include <sanitizer/tsan_interface.h>
#endif

namespace bbt::pollevent {

#ifdef _WIN32
namespace {

/**
 * @brief Windows dup SOCKET 共享 RAII 句柄：保证 WSAPoll 快照持有期间不被并发 closesocket。
 */
struct SharedSocket {
    SOCKET fd{INVALID_SOCKET};

    explicit SharedSocket(SOCKET s) noexcept
        : fd(s)
    {
    }

    ~SharedSocket() noexcept
    {
        if (fd != INVALID_SOCKET) {
            ::closesocket(fd);
            fd = INVALID_SOCKET;
        }
    }

    SharedSocket(const SharedSocket&) = delete;
    SharedSocket& operator=(const SharedSocket&) = delete;
};

/**
 * @brief Windows 就绪等待器（基于 WSAPoll + loopback UDP 唤醒）。
 *
 * 为何不把用户 SOCKET 交给 Boost.Asio ip::tcp/udp::socket::assign()（IOCP）：
 * Windows 下 CreateIoCompletionPort 绑定到底层内核 FILE_OBJECT 而非单个句柄；
 * 同一 SOCKET 经 WSADuplicateSocketW 重复 CreateEvent 或跨 EventLoop 等待时，
 * 第二次 assign 会失败（ERROR_INVALID_PARAMETER），且会永久改变用户 socket 的 IOCP 状态。
 * 改用 WSAPoll 仅做就绪探测：不绑定 IOCP、不改动用户 socket 阻塞模式、无 FD_SETSIZE 限制。
 */
class WindowsSocketWaiter {
public:
    static WindowsSocketWaiter& Instance()
    {
        // 与 Event::_Registry() 一致保持进程寿命，避免静态析构顺序与在途等待竞争。
        static auto* inst = new WindowsSocketWaiter();
        return *inst;
    }

    uint64_t Register(
        std::shared_ptr<SharedSocket> sock,
        short event_flag,
        boost::asio::io_context& ctx,
        std::function<void()> on_ready)
    {
        uint64_t token = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            EnsureStartedLocked();
            token = m_next_token++;
            WaitEntry entry;
            entry.token = token;
            entry.sock = std::move(sock);
            entry.event_flag = event_flag;
            entry.ctx = &ctx;
            entry.work = std::make_unique<WorkGuard>(boost::asio::make_work_guard(ctx));
            entry.on_ready = std::move(on_ready);
            m_entries.push_back(std::move(entry));
        }
        Wake();
        return token;
    }

    void Cancel(uint64_t token) noexcept
    {
        if (token == 0)
            return;
        bool removed = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (std::size_t i = 0; i < m_entries.size(); ++i) {
                if (m_entries[i].token == token) {
                    if (i + 1 != m_entries.size())
                        m_entries[i] = std::move(m_entries.back());
                    m_entries.pop_back();
                    removed = true;
                    break;
                }
            }
        }
        if (removed)
            Wake();
    }

private:
    using WorkGuard = boost::asio::executor_work_guard<boost::asio::io_context::executor_type>;

    struct WaitEntry {
        uint64_t token{0};
        std::shared_ptr<SharedSocket> sock;
        short event_flag{0};
        boost::asio::io_context* ctx{nullptr};
        std::unique_ptr<WorkGuard> work;
        std::function<void()> on_ready;
    };

    void InvalidateWakeSocketsLocked() noexcept
    {
        m_started = false;
        m_wake_rx = INVALID_SOCKET;
        m_wake_tx = INVALID_SOCKET;
    }

    void EnsureStartedLocked()
    {
        if (m_started)
            return;
        if (m_worker.joinable())
            m_worker.detach();
        if (!m_wsa_ref_held) {
            WSADATA wsa{};
            if (::WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
                throw std::system_error(
                    ::WSAGetLastError(), std::system_category(), "pollevent waiter WSAStartup failed");
            }
            m_wsa_ref_held = true;
        }
        if (m_wake_rx != INVALID_SOCKET) {
            ::closesocket(m_wake_rx);
            m_wake_rx = INVALID_SOCKET;
        }
        if (m_wake_tx != INVALID_SOCKET) {
            ::closesocket(m_wake_tx);
            m_wake_tx = INVALID_SOCKET;
        }

        SOCKET rx = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (rx == INVALID_SOCKET) {
            throw std::system_error(
                ::WSAGetLastError(), std::system_category(), "pollevent waiter wake_rx socket failed");
        }
        SOCKET tx = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (tx == INVALID_SOCKET) {
            const int err = ::WSAGetLastError();
            ::closesocket(rx);
            throw std::system_error(err, std::system_category(), "pollevent waiter wake_tx socket failed");
        }

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (::bind(rx, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            const int err = ::WSAGetLastError();
            ::closesocket(tx);
            ::closesocket(rx);
            throw std::system_error(err, std::system_category(), "pollevent waiter wake_rx bind failed");
        }
        int addr_len = sizeof(addr);
        if (::getsockname(rx, reinterpret_cast<sockaddr*>(&addr), &addr_len) != 0) {
            const int err = ::WSAGetLastError();
            ::closesocket(tx);
            ::closesocket(rx);
            throw std::system_error(err, std::system_category(), "pollevent waiter wake_rx getsockname failed");
        }
        u_long nonblock = 1;
        if (::ioctlsocket(rx, FIONBIO, &nonblock) != 0 || ::ioctlsocket(tx, FIONBIO, &nonblock) != 0) {
            const int err = ::WSAGetLastError();
            ::closesocket(tx);
            ::closesocket(rx);
            throw std::system_error(err, std::system_category(), "pollevent waiter wake ioctlsocket failed");
        }

        m_wake_rx = rx;
        m_wake_tx = tx;
        m_wake_addr = addr;
        m_started = true;
        try {
            m_worker = std::thread([this]() { WorkerLoop(); });
        } catch (...) {
            m_started = false;
            ::closesocket(m_wake_tx);
            ::closesocket(m_wake_rx);
            m_wake_tx = INVALID_SOCKET;
            m_wake_rx = INVALID_SOCKET;
            throw;
        }
    }

    void Wake() noexcept
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_started || m_wake_tx == INVALID_SOCKET)
            return;
        const char byte = 'w';
        const int sent =
            ::sendto(m_wake_tx, &byte, 1, 0, reinterpret_cast<const sockaddr*>(&m_wake_addr), sizeof(m_wake_addr));
        if (sent == SOCKET_ERROR) {
            const int err = ::WSAGetLastError();
            if (err != WSAEWOULDBLOCK) {
                std::fprintf(stderr, "[pollevent] waiter wake sendto failed err=%d\n", err);
            }
        }
    }

    void DrainWake(SOCKET rx) noexcept
    {
        char buf[64];
        while (::recv(rx, buf, sizeof(buf), 0) > 0) {
        }
    }

    void WorkerLoop() noexcept
    {
        constexpr int kPollTimeoutMs = 250;
        std::vector<WSAPOLLFD> pfds;
        std::vector<uint64_t> tokens;
        std::vector<std::shared_ptr<SharedSocket>> snap_socks;
        int backoff_ms = 1;

        for (;;) {
            try {
                SOCKET wake_rx = INVALID_SOCKET;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    wake_rx = m_wake_rx;
                    if (wake_rx == INVALID_SOCKET) {
                        m_started = false;
                        return;
                    }
                    pfds.clear();
                    tokens.clear();
                    snap_socks.clear();
                    pfds.reserve(m_entries.size() + 1);
                    tokens.reserve(m_entries.size());
                    snap_socks.reserve(m_entries.size());
                    WSAPOLLFD wp{};
                    wp.fd = wake_rx;
                    wp.events = POLLRDNORM;
                    pfds.push_back(wp);
                    for (const auto& e : m_entries) {
                        WSAPOLLFD p{};
                        p.fd = e.sock->fd;
                        p.events = (e.event_flag == EV_READ) ? POLLRDNORM : POLLWRNORM;
                        pfds.push_back(p);
                        tokens.push_back(e.token);
                        // 持有共享所有权直到本轮 WSAPoll 返回后释放，杜绝并发 closesocket 与句柄复用竞争。
                        snap_socks.push_back(e.sock);
                    }
                }

                const int rc = ::WSAPoll(pfds.data(), static_cast<ULONG>(pfds.size()), kPollTimeoutMs);
                // WSAPoll 返回后立即释放快照句柄引用。
                snap_socks.clear();

                if (rc == SOCKET_ERROR) {
                    const int err = ::WSAGetLastError();
                    if (err == WSANOTINITIALISED) {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        // Winsock 已被外部清理，不得在下一代重复 closesocket 旧句柄数值。
                        m_wsa_ref_held = false;
                        InvalidateWakeSocketsLocked();
                        return;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(backoff_ms));
                    backoff_ms = (backoff_ms < 16) ? (backoff_ms * 2) : 16;
                    continue;
                }
                backoff_ms = 1;
                if (rc == 0)
                    continue;

                const SHORT wake_revents = pfds[0].revents;
                if (wake_revents & (POLLERR | POLLHUP | POLLNVAL)) {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    std::fprintf(
                        stderr, "[pollevent] waiter wake socket invalid revents=%d\n", static_cast<int>(wake_revents));
                    InvalidateWakeSocketsLocked();
                    return;
                }
                if (wake_revents & POLLRDNORM)
                    DrainWake(wake_rx);

                // 持 m_mutex 执行 post：保证 Cancel() 返回前任何在途 post 已完成，避免 ctx UAF。
                // 锁序严格为 Event::m_mutex -> SocketDescriptor::reg_mutex -> WindowsSocketWaiter::m_mutex，无环。
                std::lock_guard<std::mutex> lock(m_mutex);
                for (std::size_t i = 1; i < pfds.size(); ++i) {
                    const SHORT revents = pfds[i].revents;
                    if (revents == 0)
                        continue;
                    const uint64_t tok = tokens[i - 1];
                    std::size_t pos = m_entries.size();
                    for (std::size_t j = 0; j < m_entries.size(); ++j) {
                        if (m_entries[j].token == tok) {
                            pos = j;
                            break;
                        }
                    }
                    if (pos == m_entries.size())
                        continue;
                    const short flag = m_entries[pos].event_flag;
                    const SHORT want = (flag == EV_READ)
                                           ? static_cast<SHORT>(POLLRDNORM | POLLHUP | POLLERR | POLLNVAL)
                                           : static_cast<SHORT>(POLLWRNORM | POLLHUP | POLLERR | POLLNVAL);
                    if ((revents & want) == 0)
                        continue;

                    WaitEntry ready = std::move(m_entries[pos]);
                    if (pos + 1 != m_entries.size())
                        m_entries[pos] = std::move(m_entries.back());
                    m_entries.pop_back();

                    try {
                        boost::asio::post(*ready.ctx, std::move(ready.on_ready));
                    } catch (const std::exception& e) {
                        std::fprintf(stderr, "[pollevent] waiter post failed: %s\n", e.what());
                    } catch (...) {
                        std::fprintf(stderr, "[pollevent] waiter post failed: unknown error\n");
                    }
                    ready.work.reset();
                }
            } catch (const std::exception& e) {
                snap_socks.clear();
                std::fprintf(stderr, "[pollevent] waiter loop error: %s\n", e.what());
                std::this_thread::sleep_for(std::chrono::milliseconds(backoff_ms));
                backoff_ms = (backoff_ms < 16) ? (backoff_ms * 2) : 16;
            } catch (...) {
                snap_socks.clear();
                std::fprintf(stderr, "[pollevent] waiter loop unknown error\n");
                std::this_thread::sleep_for(std::chrono::milliseconds(backoff_ms));
                backoff_ms = (backoff_ms < 16) ? (backoff_ms * 2) : 16;
            }
        }
    }

    std::mutex m_mutex;
    std::vector<WaitEntry> m_entries;
    uint64_t m_next_token{1};
    SOCKET m_wake_rx{INVALID_SOCKET};
    SOCKET m_wake_tx{INVALID_SOCKET};
    sockaddr_in m_wake_addr{};
    std::thread m_worker;
    bool m_started{false};
    bool m_wsa_ref_held{false};
};

} // namespace

/**
 * @brief Windows socket 句柄封装（WSADuplicateSocketW + WSAPoll）。
 * 支持 IPv4/IPv6 的 TCP 与 UDP socket；不绑定 IOCP、不改动用户 socket 阻塞模式。
 * 协议校验通过后由 SharedSocket 独占持有 dup_sock（同步清空外层 internal_fd），
 * 析构时先撤销等待，最后释放共享引用并在无 poll 快照持有时单次 closesocket。
 */
struct Event::SocketDescriptor {
    std::shared_ptr<SharedSocket> sock;
    std::mutex reg_mutex;
    uint64_t read_token{0};
    uint64_t write_token{0};

    SocketDescriptor(boost::asio::io_context& /*ctx*/, evutil_socket_t& internal_fd)
    {
        const SOCKET raw = static_cast<SOCKET>(internal_fd);
        WSAPROTOCOL_INFOW info{};
        int info_len = static_cast<int>(sizeof(info));
        if (::getsockopt(raw, SOL_SOCKET, SO_PROTOCOL_INFOW, reinterpret_cast<char*>(&info), &info_len) != 0) {
            throw std::system_error(
                ::WSAGetLastError(), std::system_category(), "pollevent getsockopt(SO_PROTOCOL_INFOW) failed");
        }
        if (info.iAddressFamily != AF_INET && info.iAddressFamily != AF_INET6) {
            throw std::system_error(
                WSAEAFNOSUPPORT, std::system_category(), "pollevent unsupported Windows socket address family");
        }
        const bool is_tcp = (info.iSocketType == SOCK_STREAM && info.iProtocol == IPPROTO_TCP);
        const bool is_udp = (info.iSocketType == SOCK_DGRAM && info.iProtocol == IPPROTO_UDP);
        if (!is_tcp && !is_udp) {
            throw std::system_error(
                WSAEPROTONOSUPPORT, std::system_category(), "pollevent unsupported Windows socket type or protocol");
        }
        sock = std::make_shared<SharedSocket>(raw);
        internal_fd = -1;
    }

    ~SocketDescriptor()
    {
        cancel_all();
        sock.reset();
    }

    SocketDescriptor(const SocketDescriptor&) = delete;
    SocketDescriptor& operator=(const SocketDescriptor&) = delete;

    void register_wait(boost::asio::io_context& ctx, short event_flag, std::function<void()> on_ready)
    {
        std::lock_guard<std::mutex> lock(reg_mutex);
        uint64_t& slot = (event_flag == EV_READ) ? read_token : write_token;
        if (slot != 0) {
            WindowsSocketWaiter::Instance().Cancel(slot);
            slot = 0;
        }
        slot = WindowsSocketWaiter::Instance().Register(sock, event_flag, ctx, std::move(on_ready));
    }

    void cancel_all() noexcept
    {
        std::lock_guard<std::mutex> lock(reg_mutex);
        if (read_token != 0) {
            WindowsSocketWaiter::Instance().Cancel(read_token);
            read_token = 0;
        }
        if (write_token != 0) {
            WindowsSocketWaiter::Instance().Cancel(write_token);
            write_token = 0;
        }
    }
};

namespace {
inline bool IsValidSocketHandle(evutil_socket_t fd) noexcept
{
    return fd != static_cast<evutil_socket_t>(INVALID_SOCKET) && fd != static_cast<evutil_socket_t>(-1);
}

inline void CloseSocketHandle(evutil_socket_t fd) noexcept
{
    ::closesocket(static_cast<SOCKET>(fd));
}

inline evutil_socket_t DuplicateSocketHandle(evutil_socket_t fd)
{
    const SOCKET user_sock = static_cast<SOCKET>(fd);
    WSAPROTOCOL_INFOW proto_info{};
    if (::WSADuplicateSocketW(user_sock, ::GetCurrentProcessId(), &proto_info) != 0) {
        throw std::system_error(::WSAGetLastError(), std::system_category(), "pollevent WSADuplicateSocketW failed");
    }
    const SOCKET dup_sock =
        ::WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, &proto_info, 0, WSA_FLAG_OVERLAPPED);
    if (dup_sock == INVALID_SOCKET) {
        throw std::system_error(::WSAGetLastError(), std::system_category(), "pollevent WSASocketW failed");
    }
    return static_cast<evutil_socket_t>(dup_sock);
}
} // namespace
#else
namespace {
inline bool IsValidSocketHandle(evutil_socket_t fd) noexcept
{
    return fd >= 0;
}

inline void CloseSocketHandle(evutil_socket_t fd) noexcept
{
    ::close(fd);
}
} // namespace
#endif

struct Event::CallbackRegistry {
    std::unordered_map<EventId, OnEventCallback> m_callbacks;
    std::mutex m_mutex;
};

Event::CallbackRegistry& Event::_Registry()
{
    /**
     * 与 runtime 保持进程寿命，避免静态退出与 worker 删除回调竞争。
     * Event 取消/析构仍逐项释放回调，仅注册表及其锁不做静态析构。
     */
    static auto* holder = new CallbackRegistry();
    return *holder;
}

#ifdef BBT_POLLEVENT_TESTING
namespace {

/**
 * 测试串行设置：测试在启动装配/完成线程之前写入，线程 join 之后才清除。
 */
void (*g_test_hook)(Event*, Event::TestHookPoint) = nullptr;

} // namespace

void Event::SetTestHook(void (*hook)(Event*, TestHookPoint))
{
    g_test_hook = hook;
}

void Event::RunTestHook(Event* self, TestHookPoint point)
{
    if (g_test_hook != nullptr)
        g_test_hook(self, point);
}
#endif

Event::Event(detail::EventBase* base, evutil_socket_t fd, short listen_events, const OnEventCallback& onevent_cb)
    : m_id(GenerateId())
    , m_ref_base(base)
    , m_fd(fd)
    , m_listen_events(listen_events)
{
    Assert(base != nullptr);

    /**
     * 先完成全部可能失败的资源创建，再注册 callback——构造
     * 失败时既无 m_callbacks 残留条目，也无内部 dup fd 泄漏，无需逐个
     * 异常出口回滚（此前 AddEventCallback 在 dup 之前，dup/timer 抛异常会
     * 留下孤儿回调条目）。
     *
     * 判断事件类型并创建 ASIO 对象（fd 和 timer 可共存）
     */
    bool is_fd_event = IsValidSocketHandle(fd) && (listen_events & (EV_READ | EV_WRITE | EV_CLOSED));
    bool is_timer = (listen_events & EV_TIMEOUT);

    if (is_fd_event) {
#ifndef _WIN32
        Assert(fd >= 0);
        /**
         * asio stream_descriptor 是 adopt 语义（不 dup，直接持有 fd
         * 号），epoll_reactor 内部以 fd 号为 key 管理注册项。用户侧
         * close+dup2 复用同一 fd 号后，本 Event 的延迟析构（CoPoller::DeferDestroyEvent）
         * 会按 fd 号 deregister——误删同号新 Event 刚注册的 epoll 项，
         * 造成新 waiter 永久挂起。
         * 根治：内部 dup 一个私有 fd 号供 asio 全程使用。旧 Event 析构时
         * deregister/close 的都是内部号，与用户 fd 号生命周期解耦；
         * 用户 fd 的 close/reuse 不再影响底层注册的准确性。
         */
        m_internal_fd = ::dup(fd);
        /**
         * dup 失败（EMFILE/ENFILE 资源枯竭）不能静默 adopt -1——asio 对
         * 负 fd 的行为未定义。抛异常交由 InitFdEvent 的既有重试/失败路径
         * 收敛为「等待建立失败 -1」，协程存活。
         */
        if (m_internal_fd < 0)
            throw std::system_error(errno, std::generic_category(), "pollevent dup fd failed");
        try {
            m_sd = std::make_unique<boost::asio::posix::stream_descriptor>(base->GetContext(), m_internal_fd);
        } catch (...) {
            CloseSocketHandle(m_internal_fd);
            m_internal_fd = -1;
            throw;
        }
#else
        /**
         * Windows 下通过 WSADuplicateSocketW + WSASocketW 建立私有重复句柄，
         * 与用户侧 SOCKET 生命期解耦。
         */
        m_internal_fd = DuplicateSocketHandle(fd);
        try {
            m_sd = std::make_unique<SocketDescriptor>(base->GetContext(), m_internal_fd);
        } catch (...) {
            if (IsValidSocketHandle(m_internal_fd)) {
                CloseSocketHandle(m_internal_fd);
                m_internal_fd = -1;
            }
            throw;
        }
#endif
    }
    if (is_timer) {
        try {
            m_timer = std::make_unique<boost::asio::steady_timer>(base->GetContext());
        } catch (...) {
            /**
             * fd 事件先于 timer 创建：timer 构造抛异常时回收内部 dup 句柄。
             * POSIX 先 release() 剥离所有权再关闭；Windows 由 SocketDescriptor 独占所有权，直接 reset 即可。
             */
#ifndef _WIN32
            if (m_sd) {
                m_sd->release();
            }
            if (IsValidSocketHandle(m_internal_fd)) {
                CloseSocketHandle(m_internal_fd);
                m_internal_fd = -1;
            }
#else
            m_internal_fd = -1;
#endif
            m_sd.reset();
            throw;
        }
    }

    /**
     * 全部资源就绪后才注册回调并计数——此后构造不再失败，析构走
     * CancelListen 正常回收（TakeEventCallback + close 内部 fd）。
     */
    AddEventCallback(m_id, onevent_cb);
    m_ref_base->IncEventCount();
}

Event::~Event()
{
    /**
     * 取消等待、摘除用户回调（可能在锁外重入本对象），并归还 asio 对象与内部
     * dup fd。析构后排队中的完成回调只能拿到失效的 weak_ptr。
     */
    CancelListen();
    m_ref_base->DecEventCount();
}

bool Event::EnsureWeakSelfLocked()
{
    if (m_self.expired())
        m_self = weak_from_this();
    return !m_self.expired();
}

void Event::CancelPendingLocked()
{
    if (m_sd) {
#ifndef _WIN32
        boost::system::error_code ec;
        m_sd->cancel(ec);
#else
        m_sd->cancel_all();
#endif
    }
    if (m_timer) {
        /**
         * Boost 1.90（Asio 1.38）的 basic_waitable_timer 只有抛异常的 cancel()，
         * 没有 error_code 重载；这里只服务 StartListen/Trigger 这类非析构路径。
         * 析构路径改走 ReleaseObjectsLocked 的 timer 销毁（内部用 error_code
         * cancel），见该函数注释。
         */
        m_timer->cancel();
    }
}

int Event::StartListen(uint64_t timeout)
{
    /**
     * 一次调用完成「开新一轮 → 撤旧等待 → 按事件类型重新挂载」；asio 登记也在 m_mutex 内发出，
     * 两轮 StartListen 不会交错挂载。
     */
    std::lock_guard<std::mutex> lock(m_mutex);

    /**
     * 异步登记只在 shared ownership 建立后成立：没有强引用就没有办法在回调
     * 执行期间保活。栈上构造仍可用于构造/取消/析构，但不能进入监听。
     */
    if (!EnsureWeakSelfLocked()) {
        static std::atomic_bool reported{false};
        if (!reported.exchange(true))
            std::fprintf(
                stderr,
                "[pollevent] StartListen requires shared_ptr ownership of Event id=%lld\n",
                static_cast<long long>(m_id));
        return -1;
    }

    /**
     * 新轮次：上一轮已排队的完成回调与 PERSIST 重挂全部作废。
     */
    const uint64_t round = ++m_round;

    if (timeout > 0) {
        m_timeout = bbt::core::clock::nowAfter(bbt::core::clock::milliseconds(timeout + 1)).time_since_epoch().count();
    } else {
        m_timeout = -1;
    }

    /**
     * 撤销上一轮的底层等待（fd 与 timer 可共存）：此后只有本轮挂载可以交付。
     */
    CancelPendingLocked();

    /**
     * fd 事件（可与 timer 共存）
     */
    if (m_sd) {
        if (m_listen_events & EV_READ)
            DoAsyncWaitLocked(EV_READ, round);
        if (m_listen_events & EV_WRITE)
            DoAsyncWaitLocked(EV_WRITE, round);
    }

#ifdef BBT_POLLEVENT_TESTING
    /**
     * 装配中点：fd 等待已挂、timer 尚未挂；测试在此证明完成回调与装配竞争。
     */
    RunTestHook(this, TestHookPoint::StartListenArmedFd);
#endif

    /**
     * 定时器事件（可与 fd 事件共存）
     */
    if (m_timer) {
        if (timeout > 0)
            ArmTimerLocked(timeout, round);
        return 0;
    }

    /**
     * 自定义事件：无 fd 无 timer，由 Trigger() 驱动；仅超时需要在此时建 timer
     */
    if (timeout > 0 && !IsValidSocketHandle(m_fd)) {
        m_timer = std::make_unique<boost::asio::steady_timer>(m_ref_base->GetContext());
        ArmTimerLocked(timeout, round);
    }

    return 0;
}

void Event::ArmTimerLocked(uint64_t timeout_ms, uint64_t round)
{
    m_timer->expires_after(std::chrono::milliseconds(timeout_ms));

    std::weak_ptr<Event> weak_self = m_self;
    m_timer->async_wait([weak_self, round](boost::system::error_code ec) {
        if (ec == boost::asio::error::operation_aborted)
            return;
        if (auto self = weak_self.lock())
            self->OnTimerFired(round);
    });
}

void Event::DoAsyncWaitLocked(short event_flag, uint64_t round)
{
    if (!m_sd)
        return;

#ifndef _WIN32
    auto wait_type = (event_flag == EV_READ) ? boost::asio::posix::stream_descriptor::wait_read
                                             : boost::asio::posix::stream_descriptor::wait_write;
    const evutil_socket_t fd = m_fd;
    std::weak_ptr<Event> weak_self = m_self;

    m_sd->async_wait(wait_type, [weak_self, round, event_flag, fd](boost::system::error_code ec) {
        if (ec == boost::asio::error::operation_aborted)
            return;
        if (auto self = weak_self.lock())
            self->OnFdWaitCompleted(round, event_flag, fd);
    });
#else
    const evutil_socket_t fd = m_fd;
    std::weak_ptr<Event> weak_self = m_self;
    // 在 Event 成员函数内构造回调，避免独立 waiter 直接访问 Event 私有方法。
    m_sd->register_wait(m_ref_base->GetContext(), event_flag, [weak_self, round, event_flag, fd]() {
        if (auto self = weak_self.lock())
            self->OnFdWaitCompleted(round, event_flag, fd);
    });
#endif
}

void Event::OnFdWaitCompleted(uint64_t round, short event_flag, evutil_socket_t fd)
{
#ifdef BBT_POLLEVENT_TESTING
    /**
     * 入口点：尚未取 m_mutex，测试可在此确认完成回调已进入、正与装配竞争。
     */
    RunTestHook(this, TestHookPoint::FdCompletionEnter);
#endif
    bool persist = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        /**
         * 取消/重启/自定义触发之后到达的旧轮次成功回调不得交付，也不得重挂。
         */
        if (round != m_round || !m_sd)
            return;
        /**
         * 同轮 timer 已先胜：已排队的 fd 完成不得再次交付或重挂。
         */
        if (m_timer_delivered_round == round)
            return;
        m_fd_delivered_round = round;
        /**
         * fd 已交付：撤销定时器，防止 double-fire
         */
        if (m_timer)
            m_timer->cancel();
        /**
         * m_listen_events 构造后只读；仍在锁内取快照，回调路径不直接读成员。
         */
        persist = (m_listen_events & EV_PERSIST) != 0;
    }

    /**
     * 锁外调用：用户回调可能重入 StartListen/CancelListen/析构本对象。
     */
    CallEventCallback(m_id, fd, event_flag);

    if (!persist)
        return;

    std::lock_guard<std::mutex> lock(m_mutex);
    /**
     * 回调期间若已取消或重启，新一轮的挂载由那一侧负责，这里不得重复挂。
     */
    if (round != m_round)
        return;
    DoAsyncWaitLocked(event_flag, round);
}

void Event::OnTimerFired(uint64_t round)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        /**
         * 定时器已交付：先校验轮次，再撤销同轮的 fd 等待，避免同一轮双交付
         */
        if (round != m_round || !m_timer)
            return;
        /**
         * 同轮 fd 已先胜：已排队的 timer 完成不得再次交付 EV_TIMEOUT。
         */
        if (m_fd_delivered_round == round)
            return;
        m_timer_delivered_round = round;
        if (m_sd) {
#ifndef _WIN32
            boost::system::error_code ignored;
            /**
             * timer 已交付：撤销 fd 等待，防止 double-fire
             */
            m_sd->cancel(ignored);
#else
            m_sd->cancel_all();
#endif
        }
    }

    /**
     * 锁外交付：回调可能重入 StartListen/CancelListen；外层 weak.lock() 仍持本对象，交付途中不会析构。
     */
    CallEventCallback(m_id, -1, EV_TIMEOUT);
}

int Event::CancelListen(bool need_close_fd)
{
    evutil_socket_t user_fd = -1;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        /**
         * 之后到达的完成回调一律作废
         */
        ++m_round;
        m_timeout = -1;
        if (need_close_fd && IsValidSocketHandle(m_fd)) {
            /**
             * need_close_fd 语义：由调用方要求连用户句柄一起关（保留旧行为）。
             * 取出后置 -1，重复取消不会二次关闭同一句柄。
             */
            user_fd = m_fd;
            m_fd = -1;
        }
        /**
         * 取消后本对象不再交付（用户回调随后摘除），asio 对象与内部 dup 句柄
         * 在此一次性归还：release() 与 timer 销毁都会把挂起操作以
         * operation_aborted 投递，且都不抛异常——析构（经本函数）安全。
         */
        ReleaseObjectsLocked();
    }

    if (IsValidSocketHandle(user_fd))
        CloseSocketHandle(user_fd);

    /**
     * 不在此驱动 io_context：restart/poll 排空会把取消方变成第二个驱动者，
     * 并与正在运行 poll 的线程争用同一 io_context。到期且已排队的完成回调
     * 由轮次校验丢弃。
     * 摘除的回调在锁外析构：其捕获对象可能持有本 Event（_EventHelper 即如此），
     * 在注册表锁或 m_mutex 内析构会重入 CancelListen。
     */
    OnEventCallback removed = TakeEventCallback(m_id);

    return 0;
}

int Event::Trigger(int flag)
{
    std::weak_ptr<Event> weak_self;
    uint64_t round = 0;
    evutil_socket_t fd = -1;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!EnsureWeakSelfLocked()) {
            static std::atomic_bool reported{false};
            if (!reported.exchange(true))
                std::fprintf(
                    stderr,
                    "[pollevent] Trigger requires shared_ptr ownership of Event id=%lld\n",
                    static_cast<long long>(m_id));
            return -1;
        }
        /**
         * 自定义触发会撤销底层等待，但不推进监听轮次：每次成功 post 都应交付，
         * 只有 StartListen/CancelListen 才会使已排队触发失效。
         */
        round = m_round;
        weak_self = m_self;
        /**
         * fd 必须在本临界区内快照：CancelListen(true) 会在锁内把 m_fd 置 -1，
         * post 出去的回调只读这份快照，不再回头读可变成员。
         */
        fd = m_fd;
        CancelPendingLocked();
    }

    const auto events = static_cast<short>(flag);
    boost::asio::post(m_ref_base->GetContext(), [weak_self, round, fd, events]() {
        if (auto self = weak_self.lock())
            self->OnCustomTriggered(round, fd, events);
    });
    return 0;
}

void Event::OnCustomTriggered(uint64_t round, evutil_socket_t fd, short flag)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        /**
         * 只校验轮次：Trigger 不推进轮次，连续 post 各自有效，只有 StartListen/CancelListen 能让已排队触发失效。
         */
        if (round != m_round)
            return;
    }
    CallEventCallback(m_id, fd, flag);
}

void Event::ReleaseObjectsLocked()
{
#ifndef _WIN32
    if (m_sd) {
        /**
         * Asio 1.38 的 basic_descriptor::release() 没有 error_code 重载，但实现
         * 只有 deregister_descriptor（epoll_ctl DEL 结果忽略）、cleanup 与状态
         * 复位，没有返回错误的路径；挂起操作被置 operation_aborted 并投递。
         * 返回值是内部 dup fd 号，由下一行 ::close 单次收口。
         */
        (void)m_sd->release();
        m_sd.reset();
    }
    if (IsValidSocketHandle(m_internal_fd)) {
        CloseSocketHandle(m_internal_fd);
        m_internal_fd = -1;
    }
#else
    if (m_sd) {
        // Windows 下 SocketDescriptor 独占 dup socket 所有权，析构时由 Asio 单次关闭。
        m_sd.reset();
    }
    m_internal_fd = -1;
#endif
    if (m_timer) {
        /**
         * 不调用 cancel()：1.90 的 basic_waitable_timer 只有抛异常的 cancel()；
         * 销毁 timer 会经 deadline_timer_service::destroy 用 error_code cancel
         * 等价撤销挂起等待且不抛——析构路径因此异常安全。
         */
        m_timer.reset();
    }
}

evutil_socket_t Event::GetSocket() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_fd;
}

short Event::GetEvents() const
{
    return m_listen_events;
}

EventId Event::GetEventId()
{
    return m_id;
}

int64_t Event::GetTimeoutMs() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_timeout;
}

EventId Event::GenerateId()
{
    static std::atomic_uint64_t _id{0};
    return (++_id);
}

void Event::AddEventCallback(EventId id, const OnEventCallback& cb)
{
    auto& reg = _Registry();
    std::lock_guard<std::mutex> lock(reg.m_mutex);
#ifdef BBT_TSAN_ENABLED
    __tsan_acquire(&reg.m_mutex);
#endif
    reg.m_callbacks[id] = cb;
#ifdef BBT_TSAN_ENABLED
    __tsan_release(&reg.m_mutex);
#endif
}

OnEventCallback Event::TakeEventCallback(EventId id)
{
    OnEventCallback removed;
    auto& reg = _Registry();
    std::lock_guard<std::mutex> lock(reg.m_mutex);
#ifdef BBT_TSAN_ENABLED
    __tsan_acquire(&reg.m_mutex);
#endif
    auto it = reg.m_callbacks.find(id);
    if (it == reg.m_callbacks.end()) {
#ifdef BBT_TSAN_ENABLED
        __tsan_release(&reg.m_mutex);
#endif
        return removed;
    }
    removed = std::move(it->second);
    reg.m_callbacks.erase(it);
#ifdef BBT_TSAN_ENABLED
    __tsan_release(&reg.m_mutex);
#endif
    return removed;
}

size_t Event::CallbackEntryCount()
{
    auto& reg = _Registry();
    std::lock_guard<std::mutex> lock(reg.m_mutex);
    return reg.m_callbacks.size();
}

void Event::CallEventCallback(EventId id, evutil_socket_t fd, short events)
{
    /**
     * 在注册表锁内拷一份回调、锁外调用：回调可能重入 CancelListen 再进注册表，持锁调用会自锁。
     */
    OnEventCallback cb = nullptr;
    {
        auto& reg = _Registry();
        std::lock_guard<std::mutex> lock(reg.m_mutex);
        auto it = reg.m_callbacks.find(id);
        if (it != reg.m_callbacks.end())
            cb = it->second;
    }
    if (cb)
        cb(fd, events, id);
}

} // namespace bbt::pollevent
