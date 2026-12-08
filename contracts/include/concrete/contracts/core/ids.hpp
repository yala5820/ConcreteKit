#pragma once

#include <cstdint>
#include <limits>
#include <optional>
#include <string>

namespace concrete::core {

// Opaque, owning identifiers. Only identifiers of the same domain compare.
template <class Tag>
struct Id {
    std::string value;

    friend bool operator==(const Id& a, const Id& b) { return a.value == b.value; }
    friend bool operator!=(const Id& a, const Id& b) { return !(a == b); }
    friend bool operator<(const Id& a, const Id& b) { return a.value < b.value; }
};

using TaskId = Id<struct TaskTag>;
using SessionId = Id<struct SessionTag>;
using StepId = Id<struct StepTag>;
using OperationId = Id<struct OperationTag>;
using EventId = Id<struct EventTag>;
using ArtifactId = Id<struct ArtifactTag>;

template <class Tag>
class Revision {
public:
    constexpr Revision() = default;
    explicit constexpr Revision(std::uint64_t value) : value_(value) {}
    constexpr std::uint64_t value() const noexcept { return value_; }

    // An exhausted revision space cannot produce a fresh identity.
    constexpr std::optional<Revision> next() const noexcept {
        if (value_ == std::numeric_limits<std::uint64_t>::max()) return std::nullopt;
        return Revision{value_ + 1};
    }

    friend constexpr bool operator==(Revision a, Revision b) { return a.value_ == b.value_; }
    friend constexpr bool operator!=(Revision a, Revision b) { return !(a == b); }
    friend constexpr bool operator<(Revision a, Revision b) { return a.value_ < b.value_; }

private:
    std::uint64_t value_ = 0;
};

using GoalRevision = Revision<struct GoalRevisionTag>;
using PlanRevision = Revision<struct PlanRevisionTag>;
using ToolSnapshotVersion = Revision<struct ToolSnapshotVersionTag>;

// Larger values take scheduling precedence among otherwise ready tasks.
enum class TaskPriority { Low, Normal, High, Critical };

}  // namespace concrete::core
