#pragma once

#include <concrete/contracts/core/ids.hpp>
#include <concrete/contracts/core/time.hpp>

#include <optional>
#include <utility>

namespace concrete::telemetry {

using TraceId = core::Id<struct TraceTag>;
using SpanId = core::Id<struct SpanTag>;

struct TraceContext {
    TraceId trace_id;
    SpanId span_id;
    std::optional<SpanId> parent_span_id;
    std::optional<core::SessionId> session_id;
    std::optional<core::TaskId> task_id;
    std::optional<core::StepId> step_id;
    std::optional<core::OperationId> operation_id;
    core::SteadyTimePoint started_at{};

    TraceContext child_span(SpanId child_id, core::SteadyTimePoint start) const {
        auto child = *this;
        child.parent_span_id = span_id.value.empty() ? std::nullopt : std::optional<SpanId>{span_id};
        child.span_id = std::move(child_id);
        child.started_at = start;
        return child;
    }
};

}  // namespace concrete::telemetry
