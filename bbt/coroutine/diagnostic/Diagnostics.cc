/**
 * @file Diagnostics.cc
 * @brief 进程内诊断窗口、固定容量采集与值快照分析。
 */
#include <bbt/coroutine/diagnostic/detail/DiagHooks.hpp>

#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS

#include <algorithm>
#include <array>
#include <memory>
#include <mutex>
#include <new>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace bbt::coroutine::diagnostics {

std::atomic<std::uint64_t> detail::g_diag_active_generation{0};

namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using detail::ActiveGeneration;
using detail::g_diag_active_generation;

constexpr std::size_t kShards = 64;
constexpr std::size_t kWaitSlots = 64;
constexpr std::size_t kResourceSlots = 64;
constexpr std::size_t kRunSlices = 32;
constexpr std::size_t kTaskSlots = 16;
constexpr std::size_t kMaxAnalysisWaits = 256;
constexpr std::size_t kMaxAnalysisResources = 256;
constexpr std::size_t kMaxCycleLength = 32;
constexpr std::size_t kMemoryBudget = 4 * 1024 * 1024;

struct WaitSlot {
    ActiveWaitRecord record;
    bool occupied{false};
    bool resource_counted{false};
};

struct WaitShard {
    std::mutex mu;
    std::atomic<std::uint64_t> admitted_count{0};
    std::atomic<std::uint64_t> dropped_count{0};
    std::uint64_t sample_count{0};
    std::atomic<bool> dropped{false};
    std::array<WaitSlot, kWaitSlots> slots{};
};

struct ResourceSlot {
    LockHotspotRecord record;
    std::uint64_t generation{0};
    bool destroyed{false};
};

struct ResourceShard {
    std::mutex mu;
    std::atomic<std::uint64_t> admitted_count{0};
    std::atomic<std::uint64_t> dropped_count{0};
    std::atomic<bool> dropped{false};
    std::array<ResourceSlot, kResourceSlots> slots{};
};

struct PoolTaskSlot {
    PoolTaskBinding binding;
    std::uint64_t task_gen{0};
};

struct ScheduleShard {
    std::mutex mu;
    std::atomic<std::uint64_t> admitted_count{0};
    std::atomic<std::uint64_t> dropped_count{0};
    std::uint32_t ring_head{0};
    std::uint32_t ring_count{0};
    std::atomic<bool> dropped{false};
    std::array<RunSliceSample, kRunSlices> ring{};
    std::array<PoolTaskSlot, kTaskSlots> tasks{};
};

struct DiagWorkspace {
    std::array<WaitShard, kShards> waits;
    std::array<ResourceShard, kShards> resources;
    std::array<ScheduleShard, kShards> schedule;
};

static_assert(sizeof(DiagWorkspace) <= 4 * 1024 * 1024);

std::mutex g_control_mtx;

/* 首次启用时分配；代次发布后，地址在进程内不再改变。 */
std::unique_ptr<DiagWorkspace> g_workspace;

std::uint64_t g_next_gen{0};
std::uint64_t g_last_gen{0};
std::uint64_t g_window_start_ns{0};
std::atomic<std::uint64_t> g_window_deadline_ns{0};
bool g_expired{false};
bool g_explicitly_disabled{false};
std::atomic<std::uint64_t> g_window_quota{0};
std::atomic<std::uint32_t> g_active_readers{0};
std::atomic<std::uint64_t> g_next_resource_gen{1};
std::atomic<std::uint64_t> g_next_wait_gen{1};

std::uint64_t ToNs(std::chrono::milliseconds duration) noexcept
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();
}

std::uint64_t NowNs() noexcept
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

std::size_t ShardIndex(std::uint64_t id) noexcept
{
    id ^= id >> 33;
    id *= 0xff51afd7ed558ccdULL;
    return (id ^ (id >> 33)) & (kShards - 1);
}

template <typename Shard> void DropOnShard(Shard& shard) noexcept
{
    shard.dropped_count.fetch_add(1, std::memory_order_relaxed);
    if (!shard.dropped.load(std::memory_order_relaxed))
        shard.dropped.store(true, std::memory_order_relaxed);
}

template <typename Shard> bool FastRejectQuota(Shard& shard) noexcept
{
    if (shard.admitted_count.load(std::memory_order_relaxed) >= g_window_quota.load(std::memory_order_relaxed)) {
        DropOnShard(shard);
        return true;
    }
    return false;
}

std::uint64_t TotalDropped() noexcept
{
    if (!g_workspace)
        return 0;
    std::uint64_t total = 0;
    for (const auto& shard : g_workspace->waits)
        total += shard.dropped_count.load(std::memory_order_relaxed);
    for (const auto& shard : g_workspace->resources)
        total += shard.dropped_count.load(std::memory_order_relaxed);
    for (const auto& shard : g_workspace->schedule)
        total += shard.dropped_count.load(std::memory_order_relaxed);
    return total;
}

bool CheckWindow(std::uint64_t gen, std::uint64_t deadline_ns, std::uint64_t now_ns) noexcept
{
    if (ActiveGeneration() != gen)
        return false;
    if (now_ns < deadline_ns)
        return true;
    g_diag_active_generation.compare_exchange_strong(gen, 0, std::memory_order_acq_rel);
    return false;
}

bool CheckWriteWindow(std::uint64_t gen, std::uint64_t now_ns) noexcept
{
    return CheckWindow(gen, g_window_deadline_ns.load(std::memory_order_relaxed), now_ns);
}

std::uint64_t ActiveWindowLocked(std::uint64_t now_ns) noexcept
{
    const auto gen = ActiveGeneration();
    if (gen != 0 && CheckWriteWindow(gen, now_ns))
        return gen;

    /**
     * 写入方只清除活动代次；成功的显式停用由控制锁单独记录。
     */
    if (g_last_gen != 0 && !g_explicitly_disabled)
        g_expired = true;
    return 0;
}

void ClearWorkspace(DiagWorkspace& workspace) noexcept
{
    for (auto& shard : workspace.waits) {
        std::lock_guard lock{shard.mu};
        shard.admitted_count.store(0, std::memory_order_relaxed);
        shard.sample_count = 0;
        shard.dropped.store(false, std::memory_order_relaxed);
        shard.slots = {};
    }
    for (auto& shard : workspace.resources) {
        std::lock_guard lock{shard.mu};
        shard.admitted_count.store(0, std::memory_order_relaxed);
        shard.dropped.store(false, std::memory_order_relaxed);
        shard.slots = {};
    }
    for (auto& shard : workspace.schedule) {
        std::lock_guard lock{shard.mu};
        shard.admitted_count.store(0, std::memory_order_relaxed);
        shard.ring_head = 0;
        shard.ring_count = 0;
        shard.dropped.store(false, std::memory_order_relaxed);
        shard.ring = {};
        shard.tasks = {};
    }
}

template <typename Shard> bool AdmitSample(Shard& shard, std::uint64_t gen, std::uint64_t& now_ns) noexcept
{
    if (gen == 0 || ActiveGeneration() != gen)
        return false;
    const auto admitted = shard.admitted_count.load(std::memory_order_relaxed);
    if (admitted >= g_window_quota.load(std::memory_order_relaxed)) {
        DropOnShard(shard);
        return false;
    }
    now_ns = NowNs();
    if (!CheckWriteWindow(gen, now_ns))
        return false;
    shard.admitted_count.store(admitted + 1, std::memory_order_relaxed);
    return true;
}

bool IsLock(WaitResourceKind kind) noexcept
{
    return kind == WaitResourceKind::CoMutex || kind == WaitResourceKind::CoRWMutexRead
           || kind == WaitResourceKind::CoRWMutexWrite;
}

ResourceSlot*
FindResource(ResourceShard& shard, std::uint64_t gen, std::uint64_t resource_id, std::uint64_t resource_gen) noexcept
{
    for (auto& slot : shard.slots) {
        if (slot.generation == gen && slot.record.resource_id == resource_id
            && slot.record.resource_gen == resource_gen)
            return &slot;
    }
    return nullptr;
}

ResourceSlot* GetOrAddResource(
    ResourceShard& shard,
    std::uint64_t gen,
    WaitResourceKind kind,
    std::uint64_t id,
    std::uint64_t resource_gen) noexcept
{
    ResourceSlot* free_slot = nullptr;
    for (auto& slot : shard.slots) {
        if (slot.generation == gen && slot.record.resource_id == id && slot.record.resource_gen == resource_gen)
            return slot.destroyed ? nullptr : &slot;
        if (!free_slot && slot.generation == 0)
            free_slot = &slot;
    }
    if (!free_slot) {
        DropOnShard(shard);
        return nullptr;
    }
    free_slot->generation = gen;
    free_slot->record.resource_kind = kind;
    free_slot->record.resource_id = id;
    free_slot->record.resource_gen = resource_gen;
    free_slot->record.current_holder_kind = HolderKind::Unknown;
    return free_slot;
}

void SetHolder(
    LockHotspotRecord& resource, HolderKind kind, std::uint64_t coroutine_id, std::uint32_t reader_count) noexcept
{
    resource.current_holder_kind = kind;
    resource.current_holder_coroutine_id = kind == HolderKind::UniqueCoroutine ? coroutine_id : 0;
    resource.current_reader_count = kind == HolderKind::SharedReaders ? reader_count : 0;
}

void CompleteLockWait(LockHotspotRecord& resource, std::uint64_t elapsed_ns) noexcept
{
    ++resource.completed_wait_count;
    resource.total_wait_ns += elapsed_ns;
    resource.max_wait_ns = std::max(resource.max_wait_ns, elapsed_ns);
}

/**
 * @brief 写入方需要同时持锁时，顺序固定为等待分片、资源分片。
 */
bool CountWaiter(const ActiveWaitRecord& wait, bool& resource_counted) noexcept
{
    auto& shard = g_workspace->resources[ShardIndex(wait.resource_id)];
    std::lock_guard lock{shard.mu};
    if (!CheckWriteWindow(wait.generation, NowNs()))
        return false;
    if (auto* slot =
            GetOrAddResource(shard, wait.generation, wait.resource_kind, wait.resource_id, wait.resource_gen)) {
        ++slot->record.active_waiters;
        resource_counted = true;

        /**
         * 锁等待在持原语锁时登记；即使逻辑争用限流，也可确认当前 holder。
         */
        SetHolder(slot->record, wait.holder_kind, wait.holder_coroutine_id, wait.holder_reader_count);
    }
    return true;
}

void FinishWait(const ActiveWaitRecord& wait, std::uint64_t elapsed_ns, bool count_for_hotspot) noexcept
{
    auto& shard = g_workspace->resources[ShardIndex(wait.resource_id)];
    std::lock_guard lock{shard.mu};
    if (!CheckWriteWindow(wait.generation, NowNs()))
        return;
    if (auto* slot = FindResource(shard, wait.generation, wait.resource_id, wait.resource_gen)) {
        auto& resource = slot->record;
        --resource.active_waiters;
        if (count_for_hotspot)
            CompleteLockWait(resource, elapsed_ns);
    }
}

/**
 * @brief 查询额度随栈回收，包含采集、锁外分析及异常返回。
 */
class ReaderSlot {
public:
    ReaderSlot() noexcept
    {
        auto readers = g_active_readers.load(std::memory_order_relaxed);
        while (readers < 2) {
            if (g_active_readers.compare_exchange_weak(readers, readers + 1, std::memory_order_relaxed)) {
                acquired = true;
                break;
            }
        }
    }

    ~ReaderSlot()
    {
        if (acquired)
            g_active_readers.fetch_sub(1, std::memory_order_relaxed);
    }

    ReaderSlot(const ReaderSlot&) = delete;
    ReaderSlot& operator=(const ReaderSlot&) = delete;

    bool Acquired() const noexcept { return acquired; }

private:
    bool acquired{false};
};

struct ReadWindow {
    std::uint64_t gen{0};
    std::uint64_t snapshot_ns{0};
    std::uint64_t window_deadline_ns{0};
    std::uint64_t query_deadline_ns{0};
    std::uint64_t window_duration_ns{0};
    std::size_t max_items{0};
};

template <typename Report>
ReadWindow OpenRead(const ReaderSlot& reader, const QueryOptions& opts, Report& report) noexcept
{
    report.dropped_total = TotalDropped();
    if (!reader.Acquired()) {
        report.status = SwitchStatus::Busy;
        return {};
    }
    report.status = SwitchStatus::Ok;
    if (ActiveGeneration() == 0)
        return {};
    std::unique_lock lock{g_control_mtx, std::try_to_lock};
    if (!lock.owns_lock()) {
        report.status = SwitchStatus::Busy;
        return {};
    }
    const auto now = NowNs();
    const auto gen = ActiveWindowLocked(now);
    report.generation = gen;
    if (gen == 0)
        return {};
    const auto deadline = g_window_deadline_ns.load(std::memory_order_relaxed);
    return {
        gen,
        now,
        deadline,
        now + ToNs(std::clamp(opts.timeout, 0ms, 100ms)),
        deadline - g_window_start_ns,
        std::min<std::size_t>(opts.max_items, 100)};
}

template <typename Report> bool CheckReadBudget(const ReadWindow& window, Report& report, std::uint64_t now_ns) noexcept
{
    if (now_ns < window.query_deadline_ns)
        return true;
    report.partial = true;
    report.timed_out = true;
    return false;
}

template <typename Report> bool CanRead(const ReadWindow& window, Report& report) noexcept
{
    const auto now = NowNs();
    return CheckWindow(window.gen, window.window_deadline_ns, now) && CheckReadBudget(window, report, now);
}

template <typename Report> void FinishRead(const ReadWindow& window, Report& report) noexcept
{
    const auto now = NowNs();
    if (!CheckWindow(window.gen, window.window_deadline_ns, now)) {
        report = {};
        report.status = SwitchStatus::Ok;
    } else {
        CheckReadBudget(window, report, now);
    }
    report.dropped_total = TotalDropped();
}

struct WaitCopy {
    ActiveWaitRecord record;
    std::size_t shard;
    std::size_t slot;
};

template <typename Report>
void CopyWaits(
    const ReadWindow& window,
    Report& report,
    std::vector<WaitCopy>& waits,
    std::size_t limit,
    std::uint64_t* sample_count)
{
    waits.reserve(limit);
    for (std::size_t shard_index = 0; shard_index < kShards; ++shard_index) {
        if (!CanRead(window, report))
            return;
        auto& shard = g_workspace->waits[shard_index];
        std::unique_lock lock{shard.mu, std::try_to_lock};
        if (!lock.owns_lock()) {
            report.partial = true;
            continue;
        }
        if (ActiveGeneration() != window.gen)
            return;
        report.partial |= shard.dropped.load(std::memory_order_relaxed);
        if (sample_count)
            *sample_count += shard.sample_count;
        for (std::size_t i = 0; i < shard.slots.size(); ++i) {
            const auto& slot = shard.slots[i];
            if (!slot.occupied || slot.record.generation != window.gen)
                continue;
            if (waits.size() == limit) {
                report.partial = true;
                return;
            }
            waits.push_back({slot.record, shard_index, i});
        }
    }
}

template <typename Report> void RefreshWaitHolder(const ReadWindow& window, Report& report, ActiveWaitRecord& wait)
{
    if (IsLock(wait.resource_kind) || wait.holder_kind == HolderKind::UniqueCoroutine
        || wait.holder_kind == HolderKind::SharedReaders)
        wait.holder_kind = HolderKind::Unknown;
    wait.holder_coroutine_id = 0;
    wait.holder_reader_count = 0;
    if (!IsLock(wait.resource_kind) || wait.resource_id == 0)
        return;
    auto& shard = g_workspace->resources[ShardIndex(wait.resource_id)];
    std::unique_lock lock{shard.mu, std::try_to_lock};
    if (!lock.owns_lock()) {
        report.partial = true;
        return;
    }
    if (ActiveGeneration() != window.gen)
        return;
    const auto* slot = FindResource(shard, window.gen, wait.resource_id, wait.resource_gen);
    if (slot && !slot->destroyed && slot->record.current_holder_coroutine_id != wait.coroutine_id) {
        wait.holder_kind = slot->record.current_holder_kind;
        wait.holder_coroutine_id = slot->record.current_holder_coroutine_id;
        wait.holder_reader_count = slot->record.current_reader_count;
    }
}

template <typename Report>
void RevalidateWaits(const ReadWindow& window, Report& report, const std::vector<WaitCopy>& waits)
{
    report.active_waits.reserve(waits.size());
    for (const auto& copy : waits) {
        if (!CanRead(window, report))
            return;
        auto wait = copy.record;
        RefreshWaitHolder(window, report, wait);

        /**
         * holder 可能在摘除 waiter 后才换主。先释放资源分片锁，再确认原槽代次，
         * 不逆置写入方的锁顺序，也不把已结束的等待接入图。
         */
        auto& shard = g_workspace->waits[copy.shard];
        std::unique_lock lock{shard.mu, std::try_to_lock};
        if (!lock.owns_lock()) {
            report.partial = true;
            continue;
        }
        if (ActiveGeneration() != window.gen)
            return;
        const auto& slot = shard.slots[copy.slot];
        if (slot.occupied && slot.record.generation == window.gen && slot.record.wait_gen == wait.wait_gen)
            report.active_waits.push_back(wait);
    }
}

template <typename Item, typename Better>
void KeepTop(std::vector<Item>& items, const Item& item, std::size_t limit, Better better)
{
    if (items.size() < limit) {
        items.push_back(item);
        std::push_heap(items.begin(), items.end(), better);
    } else if (limit != 0 && better(item, items.front())) {
        std::pop_heap(items.begin(), items.end(), better);
        items.back() = item;
        std::push_heap(items.begin(), items.end(), better);
    }
}

constexpr auto ByContention = [](const LockHotspotRecord& lhs, const LockHotspotRecord& rhs) {
    return lhs.completed_wait_count != rhs.completed_wait_count ? lhs.completed_wait_count > rhs.completed_wait_count
                                                                : lhs.total_wait_ns > rhs.total_wait_ns;
};
constexpr auto ByWaitTime = [](const LockHotspotRecord& lhs, const LockHotspotRecord& rhs) {
    return lhs.total_wait_ns > rhs.total_wait_ns;
};
constexpr auto ByEndTime = [](const RunSliceSample& lhs, const RunSliceSample& rhs) {
    return lhs.end_ns > rhs.end_ns;
};

void CopyHotspots(const ReadWindow& window, WaitAnalysisReport& report)
{
    std::size_t copied = 0;
    for (auto& shard : g_workspace->resources) {
        if (!CanRead(window, report))
            return;
        std::array<LockHotspotRecord, kResourceSlots> hotspots;
        std::size_t count = 0;
        {
            std::unique_lock lock{shard.mu, std::try_to_lock};
            if (!lock.owns_lock()) {
                report.partial = true;
                continue;
            }
            if (ActiveGeneration() != window.gen)
                return;
            report.partial |= shard.dropped.load(std::memory_order_relaxed);
            for (const auto& slot : shard.slots) {
                if (slot.generation == window.gen && slot.record.completed_wait_count != 0) {
                    if (copied + count == kMaxAnalysisResources) {
                        report.partial = true;
                        break;
                    }
                    hotspots[count++] = slot.record;
                }
            }
        }
        for (std::size_t i = 0; i < count; ++i) {
            if (!CanRead(window, report))
                return;
            KeepTop(report.top_by_contended_count, hotspots[i], window.max_items, ByContention);
            KeepTop(report.top_by_total_wait_ns, hotspots[i], window.max_items, ByWaitTime);
        }
        copied += count;
        if (copied > window.max_items)
            report.partial = true;
    }
}

struct WaitVertex {
    std::vector<SuspectedWaitCycleEdge> edges;
    bool on_path{false};
};

struct DfsFrame {
    WaitVertex* vertex;
    const SuspectedWaitCycleEdge* incoming;
    std::size_t next_edge{0};
};

using WaitGraph = std::unordered_map<std::uint64_t, WaitVertex>;

void FindCyclesFrom(
    const ReadWindow& window,
    WaitAnalysisReport& report,
    WaitGraph& graph,
    std::uint64_t root,
    WaitVertex& start,
    std::size_t& remaining_edges)
{
    std::vector<DfsFrame> path;
    path.reserve(kMaxCycleLength);
    path.push_back({&start, nullptr});
    start.on_path = true;
    while (!path.empty() && CanRead(window, report)) {
        auto& frame = path.back();
        if (frame.next_edge == frame.vertex->edges.size()) {
            frame.vertex->on_path = false;
            path.pop_back();
            continue;
        }
        const auto& edge = frame.vertex->edges[frame.next_edge++];
        const auto holder = edge.holder_coroutine_id;

        /**
         * 只从环中最小的协程 ID 产出该环，避免旋转重复。
         */
        if (holder < root)
            continue;
        if (holder == root) {
            if (path.size() > remaining_edges) {
                report.partial = true;
                continue;
            }
            SuspectedWaitCycle cycle;
            cycle.edges.reserve(path.size());
            for (std::size_t i = 0; i < path.size(); ++i) {
                if (!CanRead(window, report))
                    return;
                const auto& member = i + 1 < path.size() ? *path[i + 1].incoming : edge;
                cycle.edges.push_back(member);
                cycle.any_has_timeout_or_cancel |= member.has_timeout_or_cancel;
            }
            remaining_edges -= cycle.edges.size();
            report.suspected_cycles.push_back(std::move(cycle));
        } else {
            const auto next = graph.find(holder);
            if (next != graph.end() && !next->second.on_path) {
                if (path.size() == kMaxCycleLength) {
                    report.partial = true;
                    continue;
                }
                path.push_back({&next->second, &edge});
                next->second.on_path = true;
            }
        }
    }
}

void DetectCycles(const ReadWindow& window, WaitAnalysisReport& report)
{
    WaitGraph graph;
    for (const auto& wait : report.active_waits) {
        if (!CanRead(window, report))
            return;
        if (wait.coroutine_id != 0 && wait.holder_kind == HolderKind::UniqueCoroutine && wait.holder_coroutine_id != 0
            && wait.coroutine_id != wait.holder_coroutine_id) {
            graph[wait.coroutine_id].edges.push_back(
                {wait.coroutine_id,
                 wait.resource_kind,
                 wait.resource_id,
                 wait.resource_gen,
                 wait.holder_coroutine_id,
                 wait.has_timeout_or_cancel});
        }
    }
    const auto edge_key = [](const SuspectedWaitCycleEdge& edge) {
        return std::tie(edge.holder_coroutine_id, edge.resource_id, edge.resource_gen, edge.resource_kind);
    };
    for (auto& entry : graph) {
        if (!CanRead(window, report))
            return;
        auto& edges = entry.second.edges;
        std::sort(edges.begin(), edges.end(), [&](const auto& lhs, const auto& rhs) {
            if (edge_key(lhs) != edge_key(rhs))
                return edge_key(lhs) < edge_key(rhs);
            return lhs.has_timeout_or_cancel > rhs.has_timeout_or_cancel;
        });
        edges.erase(
            std::unique(
                edges.begin(),
                edges.end(),
                [&](const auto& lhs, const auto& rhs) { return edge_key(lhs) == edge_key(rhs); }),
            edges.end());
    }
    auto remaining_edges = window.max_items;
    for (auto& entry : graph) {
        if (!CanRead(window, report))
            return;
        FindCyclesFrom(window, report, graph, entry.first, entry.second, remaining_edges);
    }
}

void CopySchedule(const ReadWindow& window, ScheduleWindowSnapshot& report)
{
    for (auto& shard : g_workspace->schedule) {
        if (!CanRead(window, report))
            return;
        std::array<RunSliceSample, kRunSlices> slices;
        std::array<PoolTaskBinding, kTaskSlots> tasks;
        std::size_t slice_count = 0;
        std::size_t task_count = 0;
        {
            std::unique_lock lock{shard.mu, std::try_to_lock};
            if (!lock.owns_lock()) {
                report.partial = true;
                continue;
            }
            if (ActiveGeneration() != window.gen)
                return;
            report.partial |= shard.dropped.load(std::memory_order_relaxed);
            slice_count = shard.ring_count;
            std::copy_n(shard.ring.begin(), slice_count, slices.begin());
            for (const auto& slot : shard.tasks) {
                if (slot.task_gen != 0)
                    tasks[task_count++] = slot.binding;
            }
        }
        for (std::size_t i = 0; i < slice_count; ++i)
            KeepTop(report.recent_slices, slices[i], window.max_items, ByEndTime);
        for (std::size_t i = 0; i < task_count && report.active_pool_tasks.size() < window.max_items; ++i)
            report.active_pool_tasks.push_back(tasks[i]);
    }
}

// clang-format off
}
// clang-format on

SwitchStatus Enable(const EnableOptions& options) noexcept
{
    if (options.duration <= 0ms)
        return SwitchStatus::InvalidArgument;
    std::lock_guard lock{g_control_mtx};
    if (ActiveWindowLocked(NowNs()) != 0)
        return SwitchStatus::Busy;
    if (!g_workspace) {
        g_workspace.reset(new (std::nothrow) DiagWorkspace());
        if (!g_workspace)
            return SwitchStatus::Busy;
    }
    ClearWorkspace(*g_workspace);
    const auto gen = ++g_next_gen;
    g_last_gen = gen;
    g_window_start_ns = NowNs();
    const auto clamped = std::min(options.duration, 30000ms);
    const auto window_secs = static_cast<std::uint64_t>((clamped.count() + 999) / 1000);
    g_window_deadline_ns.store(g_window_start_ns + ToNs(clamped), std::memory_order_relaxed);
    g_window_quota.store(
        static_cast<std::uint64_t>(options.max_samples_per_sec_per_shard) * window_secs, std::memory_order_relaxed);
    g_expired = false;
    g_explicitly_disabled = false;
    g_diag_active_generation.store(gen, std::memory_order_release);
    return SwitchStatus::Ok;
}

SwitchStatus Disable() noexcept
{
    std::unique_lock lock{g_control_mtx, std::try_to_lock};
    if (!lock.owns_lock())
        return SwitchStatus::Busy;
    const auto now = NowNs();
    const auto gen = g_diag_active_generation.exchange(0, std::memory_order_acq_rel);
    if (gen != 0)
        g_explicitly_disabled = now < g_window_deadline_ns.load(std::memory_order_relaxed);
    if (g_last_gen != 0 && !g_explicitly_disabled)
        g_expired = true;
    return SwitchStatus::Ok;
}

ControlStatus Status() noexcept
{
    std::lock_guard lock{g_control_mtx};
    const bool enabled = ActiveWindowLocked(NowNs()) != 0;
    return {
        true,
        enabled,
        g_expired,
        g_last_gen,
        g_window_start_ns,
        g_window_deadline_ns.load(std::memory_order_relaxed),
        kMemoryBudget,
        g_workspace ? sizeof(DiagWorkspace) : 0,
        TotalDropped()};
}

WaitSnapshot QueryWaitSnapshot(const QueryOptions& opts) noexcept
{
    WaitSnapshot report;
    const ReaderSlot reader;
    const auto window = OpenRead(reader, opts, report);
    if (window.gen == 0)
        return report;
    report.snapshot_ns = window.snapshot_ns;
    try {
        std::vector<WaitCopy> waits;
        CopyWaits(window, report, waits, window.max_items, nullptr);
        RevalidateWaits(window, report, waits);
    } catch (const std::bad_alloc&) {
        report.partial = true;
    }
    FinishRead(window, report);
    return report;
}

WaitAnalysisReport AnalyzeWaitCyclesAndHotspots(const QueryOptions& opts) noexcept
{
    WaitAnalysisReport report;
    const ReaderSlot reader;
    const auto window = OpenRead(reader, opts, report);
    if (window.gen == 0)
        return report;
    report.window_duration_ns = window.window_duration_ns;
    try {
        std::vector<WaitCopy> waits;
        CopyWaits(window, report, waits, kMaxAnalysisWaits, &report.sample_count);
        RevalidateWaits(window, report, waits);
        DetectCycles(window, report);
        CopyHotspots(window, report);
    } catch (const std::bad_alloc&) {
        report.partial = true;
    }
    if (report.active_waits.size() > window.max_items) {
        report.partial = true;
        report.active_waits.resize(window.max_items);
    }
    std::sort_heap(report.top_by_contended_count.begin(), report.top_by_contended_count.end(), ByContention);
    std::sort_heap(report.top_by_total_wait_ns.begin(), report.top_by_total_wait_ns.end(), ByWaitTime);
    FinishRead(window, report);
    for (auto& cycle : report.suspected_cycles)
        cycle.incomplete_coverage = report.partial || report.timed_out || report.dropped_total != 0;
    return report;
}

ScheduleWindowSnapshot QueryScheduleWindow(const QueryOptions& opts) noexcept
{
    ScheduleWindowSnapshot report;
    const ReaderSlot reader;
    const auto window = OpenRead(reader, opts, report);
    if (window.gen == 0)
        return report;
    report.window_duration_ns = window.window_duration_ns;
    try {
        CopySchedule(window, report);
    } catch (const std::bad_alloc&) {
        report.partial = true;
    }
    std::sort_heap(report.recent_slices.begin(), report.recent_slices.end(), ByEndTime);
    FinishRead(window, report);
    return report;
}

namespace detail {

std::uint64_t NextResourceGen() noexcept
{
    return g_next_resource_gen.fetch_add(1, std::memory_order_relaxed);
}

WaitToken RecordWaitBegin(
    std::uint64_t co_id,
    std::int32_t worker_id,
    WaitResourceKind kind,
    std::uint64_t resource_id,
    std::uint64_t resource_gen,
    HolderKind holder_kind,
    std::uint64_t holder_co_id,
    std::uint32_t reader_count,
    std::uint64_t deadline_ns,
    std::uint64_t fd_or_wait_epoch,
    bool has_timeout_or_cancel,
    bool deadline_is_relative) noexcept
{
    const auto gen = ActiveGeneration();
    if (gen == 0)
        return {};
    const auto index = ShardIndex(co_id);
    auto& shard = g_workspace->waits[index];
    if (FastRejectQuota(shard))
        return {};
    std::lock_guard lock{shard.mu};
    std::size_t free_idx = shard.slots.size();
    for (std::size_t i = 0; i < shard.slots.size(); ++i) {
        if (!shard.slots[i].occupied) {
            free_idx = i;
            break;
        }
    }
    if (free_idx == shard.slots.size()) {
        DropOnShard(shard);
        return {};
    }
    std::uint64_t now = 0;
    if (!AdmitSample(shard, gen, now))
        return {};
    const auto resolved_deadline_ns = (deadline_is_relative && deadline_ns > 0) ? (now + deadline_ns) : deadline_ns;
    const auto wait_gen = g_next_wait_gen.fetch_add(1, std::memory_order_relaxed);
    const ActiveWaitRecord wait{
        gen,
        wait_gen,
        co_id,
        worker_id,
        kind,
        resource_id,
        resource_gen,
        holder_kind,
        holder_co_id,
        reader_count,
        now,
        resolved_deadline_ns,
        fd_or_wait_epoch,
        has_timeout_or_cancel};
    bool resource_counted = false;
    if (IsLock(kind) && resource_id != 0 && !CountWaiter(wait, resource_counted))
        return {};
    if (ActiveGeneration() != gen)
        return {};
    shard.slots[free_idx] = {wait, true, resource_counted};
    ++shard.sample_count;
    return {gen, wait_gen, static_cast<std::uint16_t>(index), static_cast<std::uint16_t>(free_idx)};
}

void RecordWaitEnd(const WaitToken& token, bool count_for_hotspot) noexcept
{
    const auto gen = ActiveGeneration();
    if (gen == 0 || gen != token.generation || !token.valid() || token.shard >= kShards || token.slot >= kWaitSlots)
        return;
    WaitSlot ended;
    std::uint64_t now = 0;
    {
        auto& shard = g_workspace->waits[token.shard];
        std::lock_guard lock{shard.mu};
        now = NowNs();
        if (!CheckWriteWindow(gen, now))
            return;
        auto& slot = shard.slots[token.slot];
        if (!slot.occupied || slot.record.generation != gen || slot.record.wait_gen != token.wait_gen)
            return;
        ended = slot;
        slot.occupied = false;
    }
    if (ended.resource_counted) {
        const auto start = ended.record.start_ns;
        FinishWait(ended.record, now >= start ? now - start : 0, count_for_hotspot);
    }
}

void RecordLockHolder(
    WaitResourceKind,
    std::uint64_t resource_id,
    std::uint64_t resource_gen,
    HolderKind holder_kind,
    std::uint64_t holder_co_id,
    std::uint32_t reader_count) noexcept
{
    const auto gen = ActiveGeneration();
    if (gen == 0 || resource_id == 0)
        return;
    auto& shard = g_workspace->resources[ShardIndex(resource_id)];
    std::lock_guard lock{shard.mu};
    auto* slot = FindResource(shard, gen, resource_id, resource_gen);
    if (!slot || slot->destroyed || !CheckWriteWindow(gen, NowNs()))
        return;
    SetHolder(slot->record, holder_kind, holder_co_id, reader_count);
}

std::uint64_t RecordLockContended(
    std::uint64_t expected_gen, WaitResourceKind kind, std::uint64_t resource_id, std::uint64_t resource_gen) noexcept
{
    if (expected_gen == 0 || ActiveGeneration() != expected_gen || resource_id == 0)
        return 0;
    auto& shard = g_workspace->resources[ShardIndex(resource_id)];
    if (FastRejectQuota(shard))
        return 0;
    std::lock_guard lock{shard.mu};
    ResourceSlot* target = nullptr;
    for (auto& slot : shard.slots) {
        if (slot.generation == expected_gen && slot.record.resource_id == resource_id
            && slot.record.resource_gen == resource_gen) {
            if (slot.destroyed)
                return 0;
            target = &slot;
            break;
        }
        if (!target && slot.generation == 0)
            target = &slot;
    }
    if (!target) {
        DropOnShard(shard);
        return 0;
    }
    std::uint64_t now = 0;
    if (!AdmitSample(shard, expected_gen, now))
        return 0;
    if (target->generation == 0) {
        target->generation = expected_gen;
        target->record.resource_kind = kind;
        target->record.resource_id = resource_id;
        target->record.resource_gen = resource_gen;
        target->record.current_holder_kind = HolderKind::Unknown;
    }
    if (target->record.contended_count == 0)
        target->record.resource_kind = kind;
    ++target->record.contended_count;
    return now;
}

void RecordLogicalLockWaitComplete(
    std::uint64_t expected_gen,
    WaitResourceKind kind,
    std::uint64_t resource_id,
    std::uint64_t resource_gen,
    std::uint64_t elapsed_ns) noexcept
{
    if (expected_gen == 0 || ActiveGeneration() != expected_gen || !IsLock(kind) || resource_id == 0)
        return;
    auto& shard = g_workspace->resources[ShardIndex(resource_id)];
    std::lock_guard lock{shard.mu};
    if (!CheckWriteWindow(expected_gen, NowNs()))
        return;
    if (auto* slot = FindResource(shard, expected_gen, resource_id, resource_gen); slot && !slot->destroyed)
        CompleteLockWait(slot->record, elapsed_ns);
}

void RecordResourceDestroyed(std::uint64_t resource_id, std::uint64_t resource_gen) noexcept
{
    const auto gen = ActiveGeneration();
    if (gen == 0 || resource_id == 0)
        return;
    auto& shard = g_workspace->resources[ShardIndex(resource_id)];
    std::lock_guard lock{shard.mu};
    if (auto* slot = FindResource(shard, gen, resource_id, resource_gen); slot && CheckWriteWindow(gen, NowNs())) {
        slot->destroyed = true;
        SetHolder(slot->record, HolderKind::Unknown, 0, 0);
    }
}

bool TryAdmitSample(std::uint64_t co_id, std::uint64_t expected_gen) noexcept
{
    if (expected_gen == 0 || ActiveGeneration() != expected_gen)
        return false;
    auto& shard = g_workspace->schedule[ShardIndex(co_id)];
    if (FastRejectQuota(shard))
        return false;
    std::lock_guard lock{shard.mu};
    std::uint64_t now = 0;
    return AdmitSample(shard, expected_gen, now);
}

void RecordRunSlice(
    std::uint64_t expected_gen,
    std::uint64_t co_id,
    std::int32_t worker_id,
    std::uint64_t ready_delay_ns,
    std::uint64_t run_duration_ns,
    std::uint64_t wake_to_resume_ns,
    std::uint64_t end_ns) noexcept
{
    if (expected_gen == 0 || ActiveGeneration() != expected_gen)
        return;
    auto& shard = g_workspace->schedule[ShardIndex(co_id)];
    std::lock_guard lock{shard.mu};
    if (!CheckWriteWindow(expected_gen, end_ns))
        return;
    if (shard.ring_count == kRunSlices) {
        DropOnShard(shard);
    } else {
        ++shard.ring_count;
    }
    shard.ring[shard.ring_head] = {co_id, worker_id, ready_delay_ns, run_duration_ns, wake_to_resume_ns, end_ns};
    shard.ring_head = (shard.ring_head + 1) % kRunSlices;
}

WaitToken RecordPoolTaskBegin(
    std::uint64_t expected_gen,
    std::uint64_t pool_id,
    std::uint64_t task_id,
    std::uint64_t worker_co_id,
    std::uint64_t enqueue_ns) noexcept
{
    if (expected_gen == 0 || ActiveGeneration() != expected_gen)
        return {};
    const auto index = ShardIndex(worker_co_id);
    auto& shard = g_workspace->schedule[index];
    std::lock_guard lock{shard.mu};
    std::size_t free_idx = shard.tasks.size();
    for (std::size_t i = 0; i < shard.tasks.size(); ++i) {
        if (shard.tasks[i].task_gen == 0) {
            free_idx = i;
            break;
        }
    }
    if (free_idx == shard.tasks.size()) {
        DropOnShard(shard);
        return {};
    }
    const auto now = NowNs();
    if (!CheckWriteWindow(expected_gen, now))
        return {};
    const auto queue_wait_ns = now >= enqueue_ns ? now - enqueue_ns : 0;
    auto& slot = shard.tasks[free_idx];
    slot = {
        {pool_id, task_id, worker_co_id, queue_wait_ns, now}, g_next_wait_gen.fetch_add(1, std::memory_order_relaxed)};
    return {expected_gen, slot.task_gen, static_cast<std::uint16_t>(index), static_cast<std::uint16_t>(free_idx)};
}

void RecordPoolTaskEnd(const WaitToken& token) noexcept
{
    const auto gen = ActiveGeneration();
    if (gen == 0 || gen != token.generation || !token.valid() || token.shard >= kShards || token.slot >= kTaskSlots)
        return;
    auto& shard = g_workspace->schedule[token.shard];
    std::lock_guard lock{shard.mu};
    if (!CheckWriteWindow(gen, NowNs()))
        return;
    auto& slot = shard.tasks[token.slot];
    if (slot.task_gen == token.wait_gen)
        slot.task_gen = 0;
}

// clang-format off
}
}
// clang-format on

#endif
