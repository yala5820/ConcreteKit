#pragma once

#include <optional>
#include <string>

namespace concrete::core {

enum class ErrorCode {
    Ok, InvalidArgument, NotFound, Unauthorized, PermissionDenied, GuardRejected,
    ConfirmationRequired, VersionMismatch, StaleDecision, BudgetExhausted, Timeout,
    Cancelled, ResourceUnavailable, QueueFull, BackendError, OutcomeUnknown,
    IllegalStateTransition, InternalError
};

struct Error {
    ErrorCode code = ErrorCode::InternalError;
    std::string message;
    std::optional<std::string> source = std::nullopt;
    bool retryable = false;
};

}  // namespace concrete::core
