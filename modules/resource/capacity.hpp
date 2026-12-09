#pragma once

#include "profile_validation.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace concrete::modules::resource::detail {

struct Demand {
    std::size_t pool;
    std::size_t workload_class;
    std::optional<std::size_t> unit;
    std::uint64_t bytes;
    std::uint64_t kv_bytes;
    std::size_t slots;
};

template<class T>
using PerClass = std::array<T, workload_count>;

struct PoolCapacity {
    std::uint64_t shared_free = 0;
    std::uint64_t kv_free = 0;
    PerClass<std::uint64_t> reserved_free{};
    PerClass<std::uint64_t> shared_used{};
};

struct Capacity {
    std::vector<PoolCapacity> pools;
    PerClass<std::optional<std::size_t>> class_slots{};
    std::vector<std::size_t> unit_slots;

    bool fits_memory(const Demand& d) const noexcept {
        const auto& p = pools[d.pool];
        return d.kv_bytes <= p.kv_free && d.bytes <= p.shared_free + p.reserved_free[d.workload_class];
    }
    bool fits_slots(const Demand& d) const noexcept {
        const auto limit = class_slots[d.workload_class];
        return (!limit || d.slots <= *limit) && (!d.unit || d.slots <= unit_slots[*d.unit]);
    }
    bool fits(const Demand& d) const noexcept { return fits_memory(d) && fits_slots(d); }

    // On the live ledger this is called only for a fitting grant. On a scratch
    // copy a waiting request earmarks up to its demand in each resource.
    void earmark(const Demand& d) noexcept {
        auto& pool = pools[d.pool];
        auto& reserved = pool.reserved_free[d.workload_class];
        const auto from_reservation = std::min(d.bytes, reserved);
        const auto from_shared = std::min(d.bytes - from_reservation, pool.shared_free);
        reserved -= from_reservation;
        pool.shared_free -= from_shared;
        pool.shared_used[d.workload_class] += from_shared;
        pool.kv_free -= std::min(d.kv_bytes, pool.kv_free);
        auto& limit = class_slots[d.workload_class];
        if (limit) *limit -= std::min(d.slots, *limit);
        if (d.unit) unit_slots[*d.unit] -= std::min(d.slots, unit_slots[*d.unit]);
    }

    void refund(const Demand& d) noexcept {
        auto& pool = pools[d.pool];
        // Charge the class's remaining leases to its reservation first,
        // regardless of which individual handle was returned.
        auto& shared_used = pool.shared_used[d.workload_class];
        const auto shared_return = std::min(shared_used, d.bytes);
        shared_used -= shared_return;
        pool.shared_free += shared_return;
        pool.reserved_free[d.workload_class] += d.bytes - shared_return;
        pool.kv_free += d.kv_bytes;
        auto& limit = class_slots[d.workload_class];
        if (limit) *limit += d.slots;
        if (d.unit) unit_slots[*d.unit] += d.slots;
    }
};

}  // namespace concrete::modules::resource::detail
