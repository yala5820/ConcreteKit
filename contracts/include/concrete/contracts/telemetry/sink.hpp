#pragma once

#include <concrete/contracts/core/value.hpp>
#include <concrete/contracts/telemetry/trace.hpp>

#include <string>

namespace concrete::telemetry {

enum class TelemetrySeverity { Debug, Info, Warn, Error };
enum class TelemetryEventKind { SpanStart, SpanEnd, MetricSample, AuditRecord, StateTransition, ResourceEvent };

struct TelemetryRecord {
    TelemetryEventKind kind = TelemetryEventKind::MetricSample;
    TelemetrySeverity severity = TelemetrySeverity::Info;
    std::string name;
    TraceContext trace;
    core::SystemTimePoint occurred_at{};
    core::Value::Object fields;
};

class ITelemetrySink {
public:
    virtual ~ITelemetrySink() = default;
    // Bounded, nonblocking emission on critical paths. The record is borrowed
    // only during emit. Apply a bounded overflow policy before deferring work.
    virtual void emit(const TelemetryRecord& record) noexcept = 0;
};

}  // namespace concrete::telemetry
