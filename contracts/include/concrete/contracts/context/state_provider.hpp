#pragma once

#include <concrete/contracts/core/ids.hpp>
#include <concrete/contracts/core/result.hpp>
#include <concrete/contracts/core/time.hpp>
#include <concrete/contracts/core/value.hpp>

#include <string>
#include <vector>

namespace concrete::context {

using EnvironmentStateVersion = core::Revision<struct EnvironmentStateVersionTag>;

struct StateQuery {
    core::SessionId session_id;
    core::TaskId task_id;
    std::vector<std::string> keys;
};

struct EnvironmentStateSnapshot {
    core::Value::Object facts;
    core::SystemTimePoint captured_at{};
    EnvironmentStateVersion state_version;
    std::vector<std::string> stale_keys;  // Consumers must revalidate these before acting.
};

class IStateProvider {
public:
    virtual ~IStateProvider() = default;
    virtual core::Result<EnvironmentStateSnapshot> read(const StateQuery& query) const = 0;
};

}  // namespace concrete::context
