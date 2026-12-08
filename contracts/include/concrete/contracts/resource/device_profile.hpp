#pragma once

#include <concrete/contracts/core/ids.hpp>
#include <concrete/contracts/core/result.hpp>
#include <concrete/contracts/core/time.hpp>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace concrete::resource {

using PhysicalPoolId = core::Id<struct PhysicalPoolTag>;
using DeviceUnitId = core::Id<struct DeviceUnitTag>;
using DeviceProfileVersion = core::Revision<struct DeviceProfileVersionTag>;

enum class MemoryDomain { HostRam, DiscreteVram, SharedSocMemory, NpuSram, Other };
enum class ComputeUnitKind { Cpu, Gpu, Npu, Dsp, Isp, Other };
enum class WorkloadClass { Inference, Vision, Audio, DomainCompute, DataTransfer, Background };

struct PhysicalMemoryPool {
    PhysicalPoolId pool_id;
    MemoryDomain domain = MemoryDomain::Other;
    std::uint64_t budget_bytes = 0;
    std::uint64_t safety_headroom_bytes = 0;
    std::uint64_t system_reserved_bytes = 0;
    std::uint64_t weights_reserved_bytes = 0;
    std::uint64_t domain_reserved_bytes = 0;
    std::uint64_t kv_sub_budget_bytes = 0;  // Cap within the dynamic budget.

    // Includes room for KV and workspace. nullopt means the configuration is invalid.
    std::optional<std::uint64_t> available_dynamic_budget_bytes() const noexcept {
        auto left = budget_bytes;
        for (auto reserved : {safety_headroom_bytes, system_reserved_bytes,
                              weights_reserved_bytes, domain_reserved_bytes}) {
            if (reserved > left) return std::nullopt;
            left -= reserved;
        }
        if (kv_sub_budget_bytes > left) return std::nullopt;
        return left;
    }

    core::Result<void> validate() const {
        if (pool_id.value.empty()) return core::Result<void>::failure({core::ErrorCode::InvalidArgument, "Empty pool ID"});
        if (!available_dynamic_budget_bytes()) {
            return core::Result<void>::failure({core::ErrorCode::InvalidArgument, "Reservations or KV cap exceed pool budget"});
        }
        return core::Result<void>::success();
    }
};

struct PoolAlias {
    std::string alias_name;
    PhysicalPoolId pool_id;
};

struct ComputePlacement {
    WorkloadClass workload_class = WorkloadClass::Background;
    DeviceUnitId unit_id;
    ComputeUnitKind unit_kind = ComputeUnitKind::Other;
    std::size_t max_concurrency = 1;
};

struct DeviceProfile {
    std::string profile_id;
    DeviceProfileVersion profile_version;
    std::vector<PhysicalMemoryPool> memory_pools;
    std::vector<PoolAlias> pool_aliases;
    std::vector<ComputePlacement> placements;
    std::size_t max_inference_concurrency = 1;
    std::size_t queue_capacity = 0;
    core::Duration queue_timeout{};

    // Borrow a physical ledger entry. Ambiguous or unbound names fail closed.
    const PhysicalMemoryPool* resolve_physical_pool(std::string_view name) const & noexcept {
        if (name.empty()) return nullptr;
        const PoolAlias* alias = nullptr;
        for (const auto& entry : pool_aliases) {
            if (entry.alias_name == name) {
                if (alias || entry.pool_id.value.empty()) return nullptr;
                alias = &entry;
            }
        }
        const std::string_view target = alias ? std::string_view(alias->pool_id.value) : name;
        const PhysicalMemoryPool* match = nullptr;
        for (const auto& pool : memory_pools) {
            if (alias && pool.pool_id.value == name) return nullptr;
            if (pool.pool_id.value == target) {
                if (match) return nullptr;
                match = &pool;
            }
        }
        return match;
    }
    const PhysicalMemoryPool* resolve_physical_pool(std::string_view) const && = delete;

    core::Result<void> validate() const {
        using Result = core::Result<void>;
        using Code = core::ErrorCode;
        if (profile_id.empty()) return Result::failure({Code::InvalidArgument, "Empty profile ID"});
        std::unordered_set<std::string_view> pools;
        for (const auto& pool : memory_pools) {
            auto valid = pool.validate();
            if (!valid.ok()) return valid;
            if (!pools.insert(pool.pool_id.value).second) {
                return Result::failure({Code::InvalidArgument, "Duplicate pool ID"});
            }
        }
        std::unordered_set<std::string_view> aliases;
        for (const auto& alias : pool_aliases) {
            if (alias.alias_name.empty() || pools.count(alias.alias_name) || !aliases.insert(alias.alias_name).second) {
                return Result::failure({Code::InvalidArgument, "Empty or conflicting pool alias"});
            }
            if (!pools.count(alias.pool_id.value)) {
                return Result::failure({Code::InvalidArgument, "Alias requires a physical pool"});
            }
        }
        for (const auto& placement : placements) {
            if (placement.unit_id.value.empty()) return Result::failure({Code::InvalidArgument, "Empty compute unit ID"});
        }
        if (queue_timeout < core::Duration::zero()) return Result::failure({Code::InvalidArgument, "Negative queue timeout"});
        return Result::success();
    }
};

}  // namespace concrete::resource
