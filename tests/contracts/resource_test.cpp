#include <concrete/contracts/resource/manager.hpp>

#include "ck_test.hpp"
#include "single_slot_manager.hpp"

#include <array>
#include <limits>
#include <type_traits>
#include <utility>

using namespace concrete::resource;
namespace core = concrete::core;

namespace {
DeviceProfile soc_profile() {
    DeviceProfile profile;
    profile.profile_id = "shared-soc";
    profile.profile_version = DeviceProfileVersion{2};
    profile.memory_pools.push_back({PhysicalPoolId{"dram"}, MemoryDomain::SharedSocMemory, 100, 10, 15, 20, 5, 40});
    profile.pool_aliases = {{"cpu-ram", PhysicalPoolId{"dram"}}, {"gpu-vram", PhysicalPoolId{"dram"}}};
    profile.placements = {{WorkloadClass::Inference, DeviceUnitId{"gpu0"}, ComputeUnitKind::Gpu, 1}};
    return profile;
}
}  // namespace

CK_TEST(ResourceProfile, SharedAliasesAndNestedKvBudget) {
    const auto profile = soc_profile();
    CK_ASSERT_TRUE(profile.validate().ok());
    const auto* physical = profile.resolve_physical_pool("dram");
    CK_ASSERT_TRUE(physical);
    CK_EXPECT_EQ(profile.resolve_physical_pool("cpu-ram"), physical);
    CK_EXPECT_EQ(profile.resolve_physical_pool("gpu-vram"), physical);
    CK_EXPECT_FALSE(profile.resolve_physical_pool("unknown"));
    CK_EXPECT_FALSE(profile.resolve_physical_pool(""));
    CK_EXPECT_EQ(physical->available_dynamic_budget_bytes(), 50u);
}

CK_TEST(ResourceProfile, RejectsAmbiguousAndDanglingBindings) {
    auto profile = soc_profile();
    profile.profile_id.clear();
    CK_EXPECT_FALSE(profile.validate().ok());
    profile = soc_profile();
    profile.memory_pools.front().pool_id.value.clear();
    CK_EXPECT_FALSE(profile.validate().ok());
    profile = soc_profile();
    profile.memory_pools.push_back(profile.memory_pools.front());
    CK_EXPECT_FALSE(profile.validate().ok());
    CK_EXPECT_FALSE(profile.resolve_physical_pool("cpu-ram"));
    for (const auto& extra : {PoolAlias{"", PhysicalPoolId{"dram"}}, PoolAlias{"dram", PhysicalPoolId{"dram"}},
                              PoolAlias{"gpu-vram", PhysicalPoolId{"dram"}}, PoolAlias{"npu", PhysicalPoolId{"missing"}},
                              PoolAlias{"indirect", PhysicalPoolId{"cpu-ram"}}}) {
        profile = soc_profile();
        profile.pool_aliases.push_back(extra);
        CK_EXPECT_FALSE(profile.validate().ok());
        CK_EXPECT_FALSE(profile.resolve_physical_pool(extra.alias_name));
    }
    profile = soc_profile();
    profile.placements.front().unit_id.value.clear();
    CK_EXPECT_FALSE(profile.validate().ok());
}

CK_TEST(ResourceProfile, FullRangeArithmeticWithoutWraparound) {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    PhysicalMemoryPool pool{PhysicalPoolId{"ram"}, MemoryDomain::HostRam, max, 0, 0, 0, 0, max};
    CK_EXPECT_TRUE(pool.validate().ok());
    CK_EXPECT_EQ(pool.available_dynamic_budget_bytes(), max);
    pool.system_reserved_bytes = max;
    CK_EXPECT_FALSE(pool.validate().ok());
    pool.kv_sub_budget_bytes = 0;
    CK_EXPECT_TRUE(pool.validate().ok());
    CK_EXPECT_EQ(pool.available_dynamic_budget_bytes(), 0u);
    pool.domain_reserved_bytes = 1;
    CK_EXPECT_FALSE(pool.validate().ok());
    CK_EXPECT_FALSE(pool.available_dynamic_budget_bytes());
    auto profile = soc_profile();
    profile.memory_pools.front().kv_sub_budget_bytes = 51;
    CK_EXPECT_FALSE(profile.validate().ok());
}

namespace {
struct ReleaseLog final : IResourceReleaser {
    struct Entry { bool first; LeaseReleaseKind kind; core::OperationId operation; };
    std::array<Entry, 2> events{};
    std::size_t count = 0;
    void release_lease(const LeaseId& id, const core::OperationId& op, LeaseReleaseKind kind) noexcept override {
        if (count < events.size()) events[count] = {id.value == "first", kind, op};
        ++count;
    }
};
}  // namespace

CK_TEST(ResourceLease, MovesTransferConfirmationAndReleaseExactlyOnce) {
    static_assert(!std::is_copy_constructible_v<ResourceLease> && !std::is_copy_assignable_v<ResourceLease>);
    static_assert(std::is_nothrow_move_constructible_v<ResourceLease> && std::is_nothrow_move_assignable_v<ResourceLease>);
    ReleaseLog log;
    {
        ResourceLease first{LeaseId{"first"}, core::OperationId{"op-first"}, PhysicalPoolId{"ram"}, 4, 1, log};
        ResourceLease second{LeaseId{"second"}, core::OperationId{"op-second"}, PhysicalPoolId{"ram"}, 8, 2, log};
        second.confirm_backend_stopped();
        ResourceLease moved(std::move(second));
        CK_EXPECT_FALSE(second.is_active());
        first = std::move(moved);
        CK_EXPECT_FALSE(moved.is_active());
        CK_ASSERT_EQ(log.count, 1u);
        CK_EXPECT_TRUE(log.events[0].first);
        CK_EXPECT_EQ(log.events[0].kind, LeaseReleaseKind::Unconfirmed);
        CK_EXPECT_EQ(log.events[0].operation, core::OperationId{"op-first"});
        CK_EXPECT_EQ(first.lease_id(), LeaseId{"second"});
        CK_EXPECT_EQ(first.granted_memory_bytes(), 8u);
        CK_EXPECT_EQ(first.granted_slots(), 2u);
        first.release();
        first.release();
    }
    CK_ASSERT_EQ(log.count, 2u);
    CK_EXPECT_FALSE(log.events[1].first);
    CK_EXPECT_EQ(log.events[1].kind, LeaseReleaseKind::BackendStoppedConfirmed);
    CK_EXPECT_EQ(log.events[1].operation, core::OperationId{"op-second"});
}

CK_TEST(ResourceManager, UnconfirmedCapacityStaysChargedAcrossAliases) {
    concrete::test::SingleSlotManager fixture{soc_profile()};
    IResourceManager& manager = fixture;
    CK_ASSERT_TRUE(manager.device_profile().validate().ok());
    ResourceRequest request;
    CK_EXPECT_EQ(request.interruptibility, Interruptibility::NonInterruptible);
    CK_EXPECT_EQ(request.concurrency_slots, 1u);
    CK_EXPECT_EQ(AdmissionDecision{}.status, AdmissionStatus::Rejected);
    request.workload_id = WorkloadId{"work"};
    request.operation_id = core::OperationId{"op"};
    request.pool_name = "gpu-vram";
    request.incremental_memory_bytes = 42;
    request.workspace_peak_bytes = 8;
    LeaseId old;
    {
        auto result = manager.admit(request);
        CK_ASSERT_TRUE(result.ok());
        CK_ASSERT_EQ(result.value().status, AdmissionStatus::Granted);
        CK_ASSERT_TRUE(result.value().lease && result.value().lease->is_active());
        CK_EXPECT_EQ(result.value().lease->pool_id(), PhysicalPoolId{"dram"});
        old = result.value().lease->lease_id();
        const auto ledger = manager.snapshot();
        CK_ASSERT_EQ(ledger.pools.size(), 1u);
        CK_EXPECT_EQ(ledger.pools.front().allocated_bytes, 50u);
        CK_EXPECT_EQ(ledger.pools.front().unconfirmed_bytes, 0u);
        // Abandon waiting without a backend stop acknowledgement.
    }
    const auto pending = manager.snapshot();
    CK_EXPECT_EQ(pending.pools.front().active_leases, 0u);
    CK_EXPECT_EQ(pending.pools.front().unconfirmed_bytes, 50u);
    CK_EXPECT_EQ(pending.pools.front().allocated_bytes, 50u);
    request.pool_name = "cpu-ram";
    manager.confirm_backend_stopped(LeaseId{"other"}, request.operation_id);
    auto busy = manager.admit(request);
    CK_ASSERT_TRUE(busy.ok() && busy.value().rejection_error);
    CK_EXPECT_EQ(busy.value().status, AdmissionStatus::Rejected);
    CK_EXPECT_EQ(busy.value().rejection_error->code, core::ErrorCode::ResourceUnavailable);
    CK_EXPECT_FALSE(busy.value().lease);
    manager.confirm_backend_stopped(old, request.operation_id);
    {
        auto next = manager.admit(request);
        CK_ASSERT_TRUE(next.ok() && next.value().lease);
        CK_EXPECT_NE(next.value().lease->lease_id(), old);
        next.value().lease->confirm_backend_stopped();
    }
    const auto done = manager.snapshot();
    CK_EXPECT_EQ(done.pools.front().allocated_bytes, 0u);
    CK_EXPECT_EQ(done.pools.front().unconfirmed_bytes, 0u);
}

CK_TEST(ResourceLease, UnusedReservationReportsRollbackExactlyOnce) {
    ReleaseLog log;
    {
        ResourceLease reserved{LeaseId{"first"}, core::OperationId{"unused"}, PhysicalPoolId{"ram"}, 4, 1, log};
        reserved.release_unused();
        reserved.release();
        CK_EXPECT_FALSE(reserved.is_active());
    }
    CK_ASSERT_EQ(log.count, 1u);
    CK_EXPECT_EQ(log.events[0].operation, core::OperationId{"unused"});
    CK_EXPECT_EQ(log.events[0].kind, LeaseReleaseKind::UnusedRollback);
}

CK_TEST(ResourceLease, StopEvidenceNeverTransfersBetweenDifferentGrants) {
    ReleaseLog log;
    {
        ResourceLease completed{LeaseId{"first"}, core::OperationId{"op-first"}, PhysicalPoolId{"ram"}, 1, 1, log};
        completed.confirm_backend_stopped();
        CK_EXPECT_EQ(log.count, 0u);
        ResourceLease running{LeaseId{"second"}, core::OperationId{"op-second"}, PhysicalPoolId{"ram"}, 1, 1, log};
        completed = std::move(running);
        CK_ASSERT_EQ(log.count, 1u);
        CK_EXPECT_TRUE(log.events[0].first && log.events[0].kind == LeaseReleaseKind::BackendStoppedConfirmed);
    }
    CK_ASSERT_EQ(log.count, 2u);
    CK_EXPECT_FALSE(log.events[1].first);
    CK_EXPECT_EQ(log.events[1].kind, LeaseReleaseKind::Unconfirmed);
}

CK_TEST(ResourceMonitor, UnknownMeasurementsAndPoolLocalCache) {
    struct Monitor final : IResourceMonitor {
        core::Result<ResourceSnapshot> sample() const override {
            ResourceSnapshot sample;
            sample.pools.push_back({PhysicalPoolId{"dram"}, 100, 10, 60, 12, 24, 1, 2});
            sample.thermal_throttled = false;
            return core::Result<ResourceSnapshot>::success(std::move(sample));
        }
    } monitor;
    CK_EXPECT_FALSE(ResourceSnapshot{}.thermal_throttled.has_value());
    const IResourceMonitor& seam = monitor;
    const auto sample = seam.sample();
    CK_ASSERT_TRUE(sample.ok());
    CK_EXPECT_EQ(sample.value().thermal_throttled, false);
    CK_EXPECT_FALSE(sample.value().host_available_memory_bytes);
    CK_ASSERT_EQ(sample.value().pools.size(), 1u);
    CK_EXPECT_EQ(sample.value().pools.front().allocated_bytes, 60u);
    CK_EXPECT_EQ(sample.value().pools.front().reclaimable_cache_bytes, 24u);
}
