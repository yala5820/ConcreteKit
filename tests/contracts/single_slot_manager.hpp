#pragma once

#include <concrete/contracts/resource/manager.hpp>

#include <chrono>
#include <utility>

namespace concrete::test {

// One physical slot and one optional waiter, shared by the contract and Gate 1 tests.
class SingleSlotManager final : public resource::IResourceManager, private resource::IResourceReleaser {
public:
    explicit SingleSlotManager(resource::DeviceProfile profile) : profile_(std::move(profile)) {
        const auto& pool = profile_.memory_pools.front();
        usage_.pool_id = pool.pool_id;
        usage_.budget_bytes = pool.budget_bytes;
        usage_.safety_headroom_bytes = pool.safety_headroom_bytes;
    }
    const resource::DeviceProfile& device_profile() const noexcept override { return profile_; }

    core::Result<resource::AdmissionDecision> admit(const resource::ResourceRequest& request,
            std::shared_ptr<resource::IAdmissionObserver> observer) override {
        using Result = core::Result<resource::AdmissionDecision>;
        const auto* pool = profile_.resolve_physical_pool(request.pool_name);
        if (!pool || request.operation_id.value.empty() || request.workload_id.value.empty()) {
            return Result::failure({core::ErrorCode::InvalidArgument, "missing resource binding"});
        }
        const auto cap = pool->available_dynamic_budget_bytes();
        resource::AdmissionDecision decision;
        if (request.cancel_token.is_cancelled()) {
            decision.rejection_error = core::Error{core::ErrorCode::Cancelled, "cancelled before dispatch"};
        } else if (request.deadline.is_expired(std::chrono::steady_clock::now())) {
            decision.rejection_error = core::Error{core::ErrorCode::Timeout, "deadline elapsed"};
        } else if (request.concurrency_slots != 1 || !cap || request.incremental_memory_bytes > *cap ||
                   request.workspace_peak_bytes > *cap - request.incremental_memory_bytes) {
            decision.rejection_error = core::Error{core::ErrorCode::ResourceUnavailable, "peak exceeds capacity"};
        } else if (!current_) {
            current_ = resource::LeaseId{std::to_string(++sequence_)};
            operation_ = request.operation_id;
            usage_.allocated_bytes = request.incremental_memory_bytes + request.workspace_peak_bytes;
            usage_.active_leases = 1;
            decision.lease.emplace(*current_, operation_, pool->pool_id, usage_.allocated_bytes, 1,
                                   static_cast<resource::IResourceReleaser&>(*this));
            decision.status = resource::AdmissionStatus::Granted;
        } else if (observer && !waiting_ && profile_.queue_capacity > 0) {
            waiting_ = Waiter{request, std::move(observer)};
            usage_.queued_requests = 1;
            decision.status = resource::AdmissionStatus::Queued;
            decision.queue_position = 0;
        } else {
            decision.rejection_error = core::Error{core::ErrorCode::ResourceUnavailable, "slot busy"};
        }
        return Result::success(std::move(decision));
    }

    void cancel_queued(const resource::WorkloadId& id) noexcept override {
        if (!waiting_ || waiting_->request.workload_id != id) return;
        auto waiter = take_waiter();
        resource::AdmissionDecision rejected;
        rejected.rejection_error = core::Error{core::ErrorCode::Cancelled, "removed from queue"};
        waiter.observer->on_admission(waiter.request.workload_id, std::move(rejected));
    }
    void confirm_backend_stopped(const resource::LeaseId& id, const core::OperationId& op) noexcept override {
        if (current_ == id && operation_ == op && usage_.active_leases == 0) return_capacity();
    }
    void rollback_unused_lease(const resource::LeaseId& id, const core::OperationId& op) noexcept override {
        if (current_ == id && operation_ == op && usage_.active_leases == 1) return_capacity();
    }
    resource::ResourceSnapshot snapshot() const override {
        return {std::chrono::system_clock::now(), {usage_}, {}, {}};
    }

private:
    struct Waiter {
        resource::ResourceRequest request;
        std::shared_ptr<resource::IAdmissionObserver> observer;
    };
    Waiter take_waiter() {
        auto waiter = std::move(*waiting_);
        waiting_.reset();
        usage_.queued_requests = 0;
        return waiter;
    }
    void release_lease(const resource::LeaseId& id, const core::OperationId& op,
                       resource::LeaseReleaseKind kind) noexcept override {
        if (current_ != id || operation_ != op || !usage_.active_leases) return;
        if (kind == resource::LeaseReleaseKind::UnusedRollback) {
            rollback_unused_lease(id, op);
            return;
        }
        usage_.active_leases = 0;
        usage_.unconfirmed_bytes = usage_.allocated_bytes;
        if (kind == resource::LeaseReleaseKind::BackendStoppedConfirmed) confirm_backend_stopped(id, op);
    }
    void return_capacity() {
        current_.reset();
        usage_.allocated_bytes = 0;
        usage_.unconfirmed_bytes = 0;
        usage_.active_leases = 0;
        if (waiting_) {
            auto waiter = take_waiter();
            auto final = admit(waiter.request, {});
            waiter.observer->on_admission(waiter.request.workload_id, std::move(final).value());
        }
    }

    resource::DeviceProfile profile_;
    resource::PoolUsageSnapshot usage_{};
    std::optional<resource::LeaseId> current_;
    core::OperationId operation_;
    std::optional<Waiter> waiting_;
    unsigned sequence_ = 0;
};

}  // namespace concrete::test
