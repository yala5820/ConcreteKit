#include <concrete/runtime/task/runtime_control.hpp>

#include "ck_test.hpp"

#include <chrono>
#include <cstdint>

using namespace concrete::core;
using namespace concrete::runtime;
using namespace std::chrono_literals;

namespace {
void expect_stop(const AdvanceCheckResult& check, ErrorCode error, std::optional<CancelReason> reason) {
    CK_EXPECT_FALSE(check.allowed);
    CK_ASSERT_TRUE(check.stop_error);
    CK_EXPECT_EQ(check.stop_error->code, error);
    CK_EXPECT_FALSE(check.stop_error->message.empty());
    CK_EXPECT_EQ(check.cancel_reason, reason);
}
}  // namespace

CK_TEST(RuntimeControl, TerminalCancellationDeadlineAndBudgetInPrecedenceOrder) {
    RuntimeControl control;
    Task task;
    CancelSource source;
    const SteadyTimePoint now{100ms};
    task.deadline = Deadline::at(now);
    CK_EXPECT_TRUE(control.allow_advance(task, source.token(), now - 1ms).allowed);
    task.budget.steps = 0;
    task.usage.steps = 1;
    expect_stop(control.allow_advance(task, source.token(), now - 1ms),
                ErrorCode::BudgetExhausted, CancelReason::BudgetExhausted);
    expect_stop(control.allow_advance(task, source.token(), now), ErrorCode::Timeout, CancelReason::TimedOut);
    source.cancel(CancelReason::SystemShutdown);
    expect_stop(control.allow_advance(task, source.token(), now), ErrorCode::Cancelled, CancelReason::SystemShutdown);
    for (auto terminal : {TaskState::Failed, TaskState::Completed, TaskState::Cancelled}) {
        task.state = terminal;
        expect_stop(control.allow_advance(task, source.token(), now), ErrorCode::IllegalStateTransition, {});
    }
}

CK_TEST(RuntimeControl, EveryBudgetDimensionUsesInclusiveLimits) {
    const RuntimeControl control;
    using Limit = std::optional<std::uint64_t> TaskBudget::*;
    using Usage = std::uint64_t BudgetUsage::*;
    struct Dimension { Limit limit; Usage usage; };
    const Dimension dimensions[] = {
        {&TaskBudget::steps, &BudgetUsage::steps}, {&TaskBudget::inferences, &BudgetUsage::inferences},
        {&TaskBudget::input_tokens, &BudgetUsage::input_tokens}, {&TaskBudget::output_tokens, &BudgetUsage::output_tokens},
        {&TaskBudget::retries, &BudgetUsage::retries}, {&TaskBudget::subtasks, &BudgetUsage::subtasks},
        {&TaskBudget::delegation_depth, &BudgetUsage::delegation_depth},
    };
    for (auto field : dimensions) {
        Task task;
        task.budget.*field.limit = 1;
        task.usage.*field.usage = 1;
        CK_EXPECT_TRUE(control.allow_advance(task, {}, {}).allowed);
        task.usage.*field.usage = 2;
        expect_stop(control.allow_advance(task, {}, {}), ErrorCode::BudgetExhausted, CancelReason::BudgetExhausted);
    }
    Task task;
    task.budget.total_tokens = 4;
    task.usage.input_tokens = 2;
    task.usage.output_tokens = 2;
    CK_EXPECT_TRUE(control.allow_advance(task, {}, {}).allowed);
    ++task.usage.input_tokens;
    expect_stop(control.allow_advance(task, {}, {}), ErrorCode::BudgetExhausted, CancelReason::BudgetExhausted);
    task.budget.total_tokens.reset();
    task.budget.total_time = 5ms;
    task.usage.elapsed = 5ms;
    CK_EXPECT_TRUE(control.allow_advance(task, {}, {}).allowed);
    task.usage.elapsed += 1ms;
    expect_stop(control.allow_advance(task, {}, {}), ErrorCode::BudgetExhausted, CancelReason::BudgetExhausted);
}

CK_TEST(RuntimeControl, OnlyConsecutiveActionsOrRejectionsStopAndProgressResetsBoth) {
    RuntimeControl control;
    const Task task;
    auto check = [&] { return control.allow_advance(task, {}, {}); };
    control.record_action_fingerprint("old");
    control.record_action_fingerprint("old");
    control.record_action_fingerprint("");
    control.record_action_fingerprint("");
    CK_EXPECT_TRUE(check().allowed);
    control.record_action_fingerprint("");
    expect_stop(check(), ErrorCode::BudgetExhausted, CancelReason::BudgetExhausted);
    const auto repeated_action_message = check().stop_error->message;
    control.record_action_fingerprint("different");
    CK_EXPECT_TRUE(check().allowed);
    control.record_rejection();
    control.record_rejection();
    CK_EXPECT_TRUE(check().allowed);
    control.record_rejection();
    expect_stop(check(), ErrorCode::BudgetExhausted, CancelReason::BudgetExhausted);
    CK_EXPECT_NE(check().stop_error->message, repeated_action_message);
    control.reset_rejections();
    CK_EXPECT_TRUE(check().allowed);
    control.record_action_fingerprint("different");
    control.record_action_fingerprint("different");
    for (int i = 0; i < 3; ++i) control.record_rejection();
    control.record_progress();
    CK_EXPECT_TRUE(check().allowed);
    control.record_action_fingerprint("different");
    control.record_rejection();
    CK_EXPECT_TRUE(check().allowed);

    RuntimeControl unlimited{{0, 0}};
    for (int i = 0; i < 10; ++i) {
        unlimited.record_action_fingerprint("same");
        unlimited.record_rejection();
    }
    CK_EXPECT_TRUE(unlimited.allow_advance(task, {}, {}).allowed);
}
