#pragma once

#include <concrete/contracts/core/error.hpp>
#include <concrete/contracts/core/operation.hpp>

#include <optional>
#include <string>
#include <vector>

namespace concrete::core {

struct Observation {
    OperationId operation_id;
    TaskId task_id;
    GoalRevision goal_revision;
    StepId step_id;
    OperationStatus status = OperationStatus::Pending;
    Value output;
    std::optional<Error> error;
    std::vector<ArtifactId> evidence_artifacts;
    SystemTimePoint observed_at{};
    bool is_late = false;  // Audit and reconcile, without advancing a terminal task.
};

struct ObservationSummary {
    OperationId operation_id;
    GoalRevision goal_revision;
    StepId step_id;
    OperationStatus status = OperationStatus::Pending;
    std::string summary;
    bool is_late = false;
};

}  // namespace concrete::core
