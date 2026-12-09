#include <concrete/modules/resource/fixed_device_resource_manager.hpp>

#include "capacity.hpp"

#include <algorithm>
#include <iterator>
#include <limits>
#include <list>
#include <map>
#include <mutex>
#include <set>
#include <utility>

namespace concrete::modules::resource {
namespace {
using namespace concrete::resource;
using core::ErrorCode;
using detail::Capacity;
using detail::Demand;
using Admission = core::Result<AdmissionDecision>;

AdmissionDecision rejected(ErrorCode code, const char* message) {
    return {AdmissionStatus::Rejected, {}, {}, core::Error{code, message}};
}

std::optional<core::Error> expired(const ResourceRequest& request, core::SteadyTimePoint now) {
    if (request.cancel_token.is_cancelled()) return core::Error{ErrorCode::Cancelled, "Workload cancelled"};
    if (request.deadline.is_expired(now)) return core::Error{ErrorCode::Timeout, "Admission deadline elapsed"};
    return {};
}

struct Waiter {
    ResourceRequest request;
    Demand demand;
    std::shared_ptr<IAdmissionObserver> observer;
    AdmissionDecision decision;  // Filled only when detached from the queue.
};
using Waiters = std::list<Waiter>;

void notify(const IResourceManager& manager, Waiters& completed) noexcept {
    if (completed.empty()) return;
    // A callback can release its lease and wake another batch immediately.
    // Append it behind earlier decisions on this thread, keeping the call
    // stack bounded. Other threads and other managers deliver independently.
    struct Delivery {
        const IResourceManager& manager;
        Waiters& pending;
        Delivery* outer;
    };
    static thread_local Delivery* current = nullptr;
    for (auto* batch = current; batch; batch = batch->outer) {
        if (&batch->manager == &manager) {
            batch->pending.splice(batch->pending.end(), completed);
            return;
        }
    }
    Delivery batch{manager, completed, current};
    current = &batch;
    while (!completed.empty()) {
        auto waiter = std::move(completed.front());
        completed.pop_front();
        waiter.observer->on_admission(waiter.request.workload_id, std::move(waiter.decision));
    }
    current = batch.outer;
}

struct Charge {
    WorkloadId workload;
    core::OperationId operation;
    Demand demand;
    bool unconfirmed = false;
};

}  // namespace

struct FixedDeviceResourceManager::State {
    State(DeviceProfile p, FixedDeviceResourceManagerOptions o, IResourceReleaser& issuer)
        : profile(std::move(p)), options(std::move(o)), owner(issuer), cache_bytes(profile.memory_pools.size()) {}

    std::optional<std::size_t> pool_index(std::string_view name) const {
        const auto* pool = profile.resolve_physical_pool(name);
        if (!pool) return {};
        return static_cast<std::size_t>(pool - profile.memory_pools.data());
    }

    core::Result<void> configure() {
        using Result = core::Result<void>;
        for (const auto& pool : profile.memory_pools) {
            auto& budget = idle.pools.emplace_back();
            budget.shared_free = *pool.available_dynamic_budget_bytes();
            budget.kv_free = pool.kv_sub_budget_bytes;
        }
        std::set<std::pair<std::size_t, std::size_t>> seen;
        for (const auto& reservation : options.reservations) {
            const auto pool = pool_index(reservation.pool_name);
            const auto cls = detail::index(reservation.workload_class);
            if (!pool || cls >= detail::workload_count || !seen.emplace(*pool, cls).second) {
                return Result::failure({ErrorCode::InvalidArgument, "Unknown or duplicate workload reservation"});
            }
            auto& budget = idle.pools[*pool];
            if (reservation.reserved_bytes > budget.shared_free) {
                return Result::failure({ErrorCode::InvalidArgument, "Reservations exceed dynamic pool capacity"});
            }
            budget.shared_free -= reservation.reserved_bytes;
            budget.reserved_free[cls] = reservation.reserved_bytes;
        }

        idle.class_slots[detail::index(WorkloadClass::Inference)] = profile.max_inference_concurrency;
        std::map<DeviceUnitId, std::size_t> units;
        for (const auto& placement : profile.placements) {
            const auto cls = detail::index(placement.workload_class);
            auto& slots = idle.class_slots[cls];
            slots = std::min(slots.value_or(placement.max_concurrency), placement.max_concurrency);
            auto unit = units.emplace(placement.unit_id, units.size());
            const auto index = unit.first->second;
            if (unit.second) idle.unit_slots.push_back(0);
            // Class limits describe alternative uses of one unit. Its total
            // capacity is the largest declared placement, never their sum.
            idle.unit_slots[index] = std::max(idle.unit_slots[index], placement.max_concurrency);
            unit_for_class[cls] = index;
        }
        available = idle;
        return Result::success();
    }

    AdmissionDecision grant(const ResourceRequest& request, const Demand& demand) {
        if (sequence == std::numeric_limits<std::uint64_t>::max()) {
            return rejected(ErrorCode::ResourceUnavailable, "Lease ID space exhausted");
        }
        LeaseId id{std::to_string(++sequence)};
        auto operation = request.operation_id;
        auto pool = profile.memory_pools[demand.pool].pool_id;
        charges.emplace(id, Charge{request.workload_id, operation, demand});
        available.earmark(demand);
        AdmissionDecision result;
        result.status = AdmissionStatus::Granted;
        result.lease.emplace(std::move(id), std::move(operation), std::move(pool), demand.bytes, demand.slots, owner);
        return result;
    }

    void complete(Waiters::iterator it, AdmissionDecision decision, Waiters& completed) {
        it->decision = std::move(decision);
        completed.splice(completed.end(), queue, it);
    }

    void drain(core::SteadyTimePoint now, Waiters& completed) {
        if (queue.empty()) return;
        auto headroom = available;
        for (auto next = queue.begin(); next != queue.end();) {
            auto it = next++;
            if (auto error = expired(it->request, now)) {
                complete(it, {AdmissionStatus::Rejected, {}, {}, std::move(error)}, completed);
            } else {
                const bool fits = headroom.fits(it->demand);
                headroom.earmark(it->demand);
                if (fits) complete(it, grant(it->request, it->demand), completed);
            }
        }
    }

    bool duplicate(const WorkloadId& id) const {
        return std::any_of(charges.begin(), charges.end(), [&](const auto& entry) {
            return !entry.second.unconfirmed && entry.second.workload == id;
        }) || std::any_of(queue.begin(), queue.end(), [&](const Waiter& waiter) {
            return waiter.request.workload_id == id;
        });
    }

    Admission admit(const ResourceRequest& request, const std::shared_ptr<IAdmissionObserver>& observer,
                    core::SteadyTimePoint now) {
        const auto pool = pool_index(request.pool_name);
        const auto cls = detail::index(request.workload_class);
        if (!pool || cls >= detail::workload_count || request.workload_id.value.empty() ||
            request.operation_id.value.empty() || request.concurrency_slots == 0) {
            return Admission::failure({ErrorCode::InvalidArgument, "Invalid resource request binding or slot count"});
        }
        if (request.workspace_peak_bytes > std::numeric_limits<std::uint64_t>::max() - request.incremental_memory_bytes) {
            return Admission::failure({ErrorCode::InvalidArgument, "Peak byte count overflows"});
        }
        if (stopped) return Admission::success(rejected(ErrorCode::Cancelled, "Resource manager shut down"));
        if (auto error = expired(request, now)) {
            return Admission::success({AdmissionStatus::Rejected, {}, {}, std::move(error)});
        }
        if (duplicate(request.workload_id)) {
            return Admission::failure({ErrorCode::InvalidArgument, "Workload ID is already active or queued"});
        }
        const auto rate = options.bytes_per_kv_token;
        if (rate && request.kv_tokens_requested > idle.pools[*pool].kv_free / rate) {
            return Admission::success(rejected(ErrorCode::BudgetExhausted, "KV demand exceeds pool sub-budget"));
        }
        const Demand demand{*pool, cls, unit_for_class[cls], request.incremental_memory_bytes + request.workspace_peak_bytes,
                            request.kv_tokens_requested * rate, request.concurrency_slots};
        if (!idle.fits_memory(demand)) {
            return Admission::success(rejected(ErrorCode::BudgetExhausted, "Peak demand exceeds workload budget"));
        }
        if (!idle.fits_slots(demand)) {
            return Admission::success(rejected(ErrorCode::ResourceUnavailable, "Slot demand exceeds compute limit"));
        }
        // Stable insertion after equal priorities implements FIFO without a wrapping sequence.
        auto position = std::find_if(queue.begin(), queue.end(), [&](const Waiter& w) {
            return w.request.priority < request.priority;
        });
        if (available.fits(demand)) {
            if (position == queue.begin()) return Admission::success(grant(request, demand));
            auto headroom = available;
            for (auto it = queue.begin(); it != position; ++it) headroom.earmark(it->demand);
            if (headroom.fits(demand)) return Admission::success(grant(request, demand));
        }
        if (!observer || profile.queue_capacity == 0) {
            return Admission::success(rejected(ErrorCode::ResourceUnavailable, "Resource capacity is busy"));
        }
        if (queue.size() >= profile.queue_capacity) {
            return Admission::success(rejected(ErrorCode::QueueFull, "Admission queue is full"));
        }
        const auto rank = static_cast<std::size_t>(std::distance(queue.begin(), position));
        auto waiter = queue.emplace(position, Waiter{request, demand, observer, {}});
        if (profile.queue_timeout > core::Duration::zero()) {
            const auto remaining = request.deadline.remaining(now);
            if (!remaining || profile.queue_timeout < *remaining) {
                waiter->request.deadline = core::Deadline::after(profile.queue_timeout, now);
            }
        }
        return Admission::success({AdmissionStatus::Queued, {}, rank, {}});
    }

    // Active and unconfirmed occupancy share one charge. Only its owner state
    // and the exact lease/operation identity authorize a transition or refund.
    void release(const LeaseId& id, const core::OperationId& op, bool from_unconfirmed,
                 LeaseReleaseKind kind, Waiters& completed) {
        auto it = charges.find(id);
        if (it == charges.end() || it->second.operation != op || it->second.unconfirmed != from_unconfirmed) return;
        if (kind == LeaseReleaseKind::Unconfirmed) {
            it->second.unconfirmed = true;
        } else {
            available.refund(it->second.demand);
            charges.erase(it);
        }
        if (!queue.empty()) drain(options.now(), completed);
    }

    const DeviceProfile profile;
    const FixedDeviceResourceManagerOptions options;
    IResourceReleaser& owner;
    Capacity idle;
    Capacity available;
    detail::PerClass<std::optional<std::size_t>> unit_for_class{};
    std::mutex mutex;
    std::vector<std::uint64_t> cache_bytes;
    std::map<LeaseId, Charge> charges;
    Waiters queue;
    std::uint64_t sequence = 0;
    bool stopped = false;
};

FixedDeviceResourceManager::FixedDeviceResourceManager(DeviceProfile profile, FixedDeviceResourceManagerOptions options)
    : state_(std::make_unique<State>(std::move(profile), std::move(options), static_cast<IResourceReleaser&>(*this))) {}

core::Result<std::unique_ptr<FixedDeviceResourceManager>> FixedDeviceResourceManager::create(
        DeviceProfile profile, FixedDeviceResourceManagerOptions options) {
    using Result = core::Result<std::unique_ptr<FixedDeviceResourceManager>>;
    auto valid = detail::validate_profile(profile);
    if (!valid.ok()) return Result::failure(std::move(valid).error());
    if (!options.now || !options.system_now) return Result::failure({ErrorCode::InvalidArgument, "Missing clock"});
    std::unique_ptr<FixedDeviceResourceManager> manager(new FixedDeviceResourceManager(std::move(profile), std::move(options)));
    auto configured = manager->state_->configure();
    if (!configured.ok()) return Result::failure(std::move(configured).error());
    return Result::success(std::move(manager));
}

FixedDeviceResourceManager::~FixedDeviceResourceManager() { shutdown(); }

const DeviceProfile& FixedDeviceResourceManager::device_profile() const noexcept { return state_->profile; }

Admission FixedDeviceResourceManager::admit(const ResourceRequest& request, std::shared_ptr<IAdmissionObserver> observer) {
    Waiters completed;
    std::unique_lock<std::mutex> lock(state_->mutex);
    const auto now = state_->options.now();
    state_->drain(now, completed);
    auto result = state_->admit(request, observer, now);
    lock.unlock();
    notify(*this, completed);
    return result;
}

void FixedDeviceResourceManager::poll_timeouts() noexcept {
    Waiters completed;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->drain(state_->options.now(), completed);
    }
    notify(*this, completed);
}

void FixedDeviceResourceManager::cancel_queued(const WorkloadId& id) noexcept {
    Waiters completed;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        auto it = std::find_if(state_->queue.begin(), state_->queue.end(),
                               [&](const Waiter& w) { return w.request.workload_id == id; });
        if (it == state_->queue.end()) return;
        state_->complete(it, rejected(ErrorCode::Cancelled, "Removed from admission queue"), completed);
        state_->drain(state_->options.now(), completed);
    }
    notify(*this, completed);
}

void FixedDeviceResourceManager::release_lease(const LeaseId& id, const core::OperationId& op,
                                               LeaseReleaseKind kind) noexcept {
    Waiters completed;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->release(id, op, false, kind, completed);
    }
    notify(*this, completed);
}

void FixedDeviceResourceManager::confirm_backend_stopped(const LeaseId& id, const core::OperationId& op) noexcept {
    Waiters completed;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->release(id, op, true, LeaseReleaseKind::BackendStoppedConfirmed, completed);
    }
    notify(*this, completed);
}

void FixedDeviceResourceManager::rollback_unused_lease(const LeaseId& id, const core::OperationId& op) noexcept {
    release_lease(id, op, LeaseReleaseKind::UnusedRollback);
}

void FixedDeviceResourceManager::report_reclaimable_cache_bytes(std::string_view pool_name, std::uint64_t bytes) noexcept {
    if (auto pool = state_->pool_index(pool_name)) {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->cache_bytes[*pool] = bytes;
    }
}

ResourceSnapshot FixedDeviceResourceManager::snapshot() const {
    ResourceSnapshot result;
    result.captured_at = state_->options.system_now();
    if (const auto* monitor = state_->options.host_monitor) {
        auto sample = monitor->sample();
        if (sample.ok()) {
            result.thermal_throttled = sample.value().thermal_throttled;
            result.host_available_memory_bytes = sample.value().host_available_memory_bytes;
        }
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    for (const auto& pool : state_->profile.memory_pools) {
        result.pools.push_back({pool.pool_id, pool.budget_bytes, pool.safety_headroom_bytes, 0, 0,
                                state_->cache_bytes[result.pools.size()], 0, 0});
    }
    for (const auto& entry : state_->charges) {
        const auto& charge = entry.second;
        auto& usage = result.pools[charge.demand.pool];
        usage.allocated_bytes += charge.demand.bytes;
        if (charge.unconfirmed) usage.unconfirmed_bytes += charge.demand.bytes;
        else ++usage.active_leases;
    }
    for (const auto& waiter : state_->queue) ++result.pools[waiter.demand.pool].queued_requests;
    return result;
}

void FixedDeviceResourceManager::shutdown() noexcept {
    Waiters completed;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->stopped = true;
        while (!state_->queue.empty()) {
            state_->complete(state_->queue.begin(), rejected(ErrorCode::Cancelled, "Resource manager shut down"), completed);
        }
    }
    notify(*this, completed);
}

}  // namespace concrete::modules::resource
