#include <concrete/contracts/core/task.hpp>

#include "ck_test.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>
#include <type_traits>

using namespace concrete::core;
using namespace std::chrono_literals;

CK_TEST(CoreTask, All49Transitions) {
    using S = TaskState;
    constexpr std::array states{S::Pending, S::Running, S::Waiting, S::Suspended,
                                S::Completed, S::Failed, S::Cancelled};
    constexpr bool allowed[7][7] = {
        {false, true,  false, false, false, false, true },
        {false, false, true,  true,  true,  true,  true },
        {false, true,  false, true,  false, true,  true },
        {false, true,  false, false, false, true,  true },
        {false, false, false, false, false, false, false},
        {false, false, false, false, false, false, false},
        {false, false, false, false, false, false, false},
    };
    for (std::size_t from = 0; from < states.size(); ++from) {
        CK_EXPECT_EQ(is_terminal(states[from]), from >= 4);
        for (std::size_t to = 0; to < states.size(); ++to) {
            CK_EXPECT_EQ(can_transition(states[from], states[to]), allowed[from][to]);
        }
    }
}

CK_TEST(CoreBudget, IndependentLimitsAndRemainingCapacity) {
    using Limit = std::optional<std::uint64_t> TaskBudget::*;
    using Used = std::uint64_t BudgetUsage::*;
    struct Dimension { Limit limit; Used used; };
    constexpr Dimension dimensions[] = {
        {&TaskBudget::steps, &BudgetUsage::steps},
        {&TaskBudget::inferences, &BudgetUsage::inferences},
        {&TaskBudget::input_tokens, &BudgetUsage::input_tokens},
        {&TaskBudget::output_tokens, &BudgetUsage::output_tokens},
        {&TaskBudget::retries, &BudgetUsage::retries},
        {&TaskBudget::delegation_depth, &BudgetUsage::delegation_depth},
        {&TaskBudget::subtasks, &BudgetUsage::subtasks},
    };
    for (const auto& field : dimensions) {
        TaskBudget limits;
        BudgetUsage usage;
        usage.*field.used = 3;
        auto result = assess_budget(limits, usage);
        CK_EXPECT_FALSE(result.exceeded);
        CK_EXPECT_FALSE(result.remaining.*field.limit);
        limits.*field.limit = 4;
        result = assess_budget(limits, usage);
        CK_EXPECT_FALSE(result.exceeded);
        CK_EXPECT_EQ(result.remaining.*field.limit, 1u);
        limits.*field.limit = 3;
        result = assess_budget(limits, usage);
        CK_EXPECT_FALSE(result.exceeded);
        CK_EXPECT_EQ(result.remaining.*field.limit, 0u);
        limits.*field.limit = 0;
        result = assess_budget(limits, usage);
        CK_EXPECT_TRUE(result.exceeded);
        CK_EXPECT_EQ(result.remaining.*field.limit, 0u);
    }
}

CK_TEST(CoreBudget, TotalTokensAndSteadyElapsedTime) {
    TaskBudget limits;
    BudgetUsage usage;
    limits.total_tokens = std::numeric_limits<std::uint64_t>::max();
    usage.input_tokens = *limits.total_tokens - 1;
    usage.output_tokens = 1;
    CK_EXPECT_EQ(usage.total_tokens(), limits.total_tokens);
    limits.total_time = 3ms;
    usage.elapsed = 2ms;
    auto result = assess_budget(limits, usage);
    CK_EXPECT_FALSE(result.exceeded);
    CK_EXPECT_EQ(result.remaining.total_tokens, 0u);
    CK_EXPECT_EQ(result.remaining.total_time, 1ms);
    usage.output_tokens = 2;  // The mathematical total is UINT64_MAX + 1.
    CK_EXPECT_FALSE(usage.total_tokens());
    result = assess_budget(limits, usage);
    CK_EXPECT_TRUE(result.exceeded);
    CK_EXPECT_EQ(result.remaining.total_tokens, 0u);
    limits.total_tokens.reset();
    usage.elapsed = 3ms;
    result = assess_budget(limits, usage);
    CK_EXPECT_FALSE(result.exceeded);
    CK_EXPECT_EQ(result.remaining.total_time, 0ms);
    CK_EXPECT_FALSE(result.remaining.total_tokens);
    usage.elapsed += 1ms;
    result = assess_budget(limits, usage);
    CK_EXPECT_TRUE(result.exceeded);
    CK_EXPECT_EQ(result.remaining.total_time, 0ms);
    limits.total_time.reset();
    result = assess_budget(limits, usage);
    CK_EXPECT_FALSE(result.exceeded);
    CK_EXPECT_FALSE(result.remaining.total_time);
}

CK_TEST(CoreTask, SnapshotOwnsOneRevisionAndCompactProgress) {
    Task task;
    CK_EXPECT_EQ(task.state, TaskState::Pending);
    CK_EXPECT_EQ(task.mode, ExecutionMode::Loop);
    CK_EXPECT_FALSE(task.plan_revision || task.terminal_error || task.cancel_reason || task.allow_cloud_upload);
    task.task_id = TaskId{"child"};
    task.parent_task_id = TaskId{"parent"};
    task.session_id = SessionId{"session"};
    task.mode = ExecutionMode::Pipeline;
    task.state = TaskState::Waiting;
    task.goal.objective = "verify the reading";
    task.goal_revision = GoalRevision{4};
    task.plan_revision = PlanRevision{2};
    task.facts["ready"] = false;
    task.budget.steps = 5;
    task.usage.steps = 2;
    task.in_flight.push_back({OperationId{"op"}, task.goal_revision, StepId{"s"},
                              OperationKind::ExecuteTool, OperationStatus::Accepted, "read"});
    task.last_observation = ObservationSummary{OperationId{"old"}, GoalRevision{3}, StepId{"previous"},
                                                OperationStatus::Unknown, "receipt missing", true};
    TaskSnapshot snapshot{task};
    static_assert(std::is_same_v<decltype(snapshot.task()), const Task&>);
    static_assert(std::is_same_v<decltype(snapshot.remaining_budget()), const TaskBudget&>);
    task.goal.objective = "new goal";
    task.goal_revision = *task.goal_revision.next();
    task.plan_revision.reset();
    task.facts["ready"] = true;
    task.in_flight.clear();
    task.last_observation.reset();
    ++task.usage.steps;

    const auto& frozen = snapshot.task();
    CK_EXPECT_EQ(frozen.parent_task_id, TaskId{"parent"});
    CK_EXPECT_EQ(frozen.mode, ExecutionMode::Pipeline);
    CK_EXPECT_EQ(frozen.state, TaskState::Waiting);
    CK_EXPECT_EQ(frozen.goal.objective, "verify the reading");
    CK_EXPECT_EQ(frozen.goal_revision, GoalRevision{4});
    CK_EXPECT_EQ(frozen.plan_revision, PlanRevision{2});
    CK_ASSERT_EQ(frozen.facts.count("ready"), 1u);
    CK_EXPECT_EQ(frozen.facts.at("ready"), Value{false});
    CK_ASSERT_EQ(frozen.in_flight.size(), 1u);
    CK_EXPECT_EQ(frozen.in_flight.front().status, OperationStatus::Accepted);
    CK_ASSERT_TRUE(frozen.last_observation);
    CK_EXPECT_EQ(frozen.last_observation->goal_revision, GoalRevision{3});
    CK_EXPECT_TRUE(frozen.last_observation->is_late);
    CK_EXPECT_EQ(snapshot.remaining_budget().steps, 3u);
}

CK_TEST(TaskSnapshot, RetainsFailureDetails) {
    Task failed;
    failed.state = TaskState::Failed;
    failed.terminal_error = Error{ErrorCode::BackendError, "operation failed"};
    const TaskSnapshot snapshot{failed};
    failed.terminal_error.reset();
    CK_ASSERT_TRUE(snapshot.task().terminal_error);
    CK_EXPECT_EQ(snapshot.task().terminal_error->code, ErrorCode::BackendError);
    CK_EXPECT_FALSE(snapshot.task().cancel_reason);
}
