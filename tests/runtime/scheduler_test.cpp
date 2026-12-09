#include "scheduler_test_support.hpp"
#include "ck_test.hpp"

#include <array>
#include <vector>

using namespace scheduler_test;

CK_TEST(Scheduler, PriorityFifoAndOneEventPerTurn) {
    ManualExecutor executor;
    Driver driver;
    TaskScheduler scheduler(executor, manual_time());
    std::vector<std::string> order;
    driver.handle = [&](auto&, const Event& e, auto) { order.push_back(e.task_id->value); };
    const std::array priorities{TaskPriority::Low, TaskPriority::Normal, TaskPriority::High,
                                TaskPriority::High, TaskPriority::Critical};
    for (std::size_t i = 0; i < priorities.size(); ++i) {
        auto p = params(std::to_string(i), priorities[i]);
        CK_ASSERT_TRUE(scheduler.register_task(p, driver).ok());
        CK_EXPECT_FALSE(scheduler.register_task(p, driver).ok());
        CK_ASSERT_TRUE(scheduler.post_event(event(p.task_id, EventKind::TaskSubmitted)));
    }
    CK_EXPECT_TRUE(order.empty());
    CK_EXPECT_EQ(executor.pending_count(), 5u);
    CK_ASSERT_TRUE(scheduler.post_event(event(TaskId{"2"})));
    CK_ASSERT_TRUE(scheduler.post_event(event(TaskId{"2"})));
    CK_EXPECT_EQ(executor.pending_count(), 5u);
    executor.run_all();
    CK_EXPECT_EQ(order, (std::vector<std::string>{"4","2","3","2","2","1","0"}));
    order.clear();
    for (int i = 0; i < 3; ++i) CK_ASSERT_TRUE(scheduler.post_event(event(TaskId{"0"})));
    CK_ASSERT_TRUE(executor.run_one());
    CK_ASSERT_TRUE(scheduler.post_event(event(TaskId{"4"})));
    executor.run_all();
    CK_EXPECT_EQ(order, (std::vector<std::string>{"0","4","0","0"}));
    CK_EXPECT_FALSE(scheduler.post_event(Event{}));
    CK_EXPECT_FALSE(scheduler.post_event(event(TaskId{"absent"})));
}

CK_TEST(Scheduler, VirtualTimersOrderCancellationAndReentrantGoalUpdate) {
    SteadyTimePoint clock{};
    ManualExecutor executor;
    Driver driver;
    TaskScheduler scheduler(executor, {[&] { return clock; }, false});
    TaskId id{"task"};
    std::vector<std::string> seen;
    driver.handle = [&](auto&, const Event& e, auto now) {
        CK_EXPECT_EQ(now, clock);
        if (e.kind == EventKind::TaskSubmitted) {
            CK_EXPECT_EQ(scheduler.update_goal(id, TaskGoal{"new", {}, {}}, GoalRevision{1}).value(), GoalRevision{2});
            const auto snapshot = scheduler.query_task(id).value();
            CK_EXPECT_EQ(snapshot.task().goal_revision, GoalRevision{2});
            CK_EXPECT_TRUE(seen.empty());
        } else if (e.kind == EventKind::GoalUpdated) {
            seen.push_back("updated");
        } else {
            CK_EXPECT_EQ(e.kind, EventKind::TimerFired);
            seen.push_back(e.event_id.value);
        }
    };
    CK_ASSERT_TRUE(scheduler.register_task(params("task"), driver).ok());
    CK_ASSERT_TRUE(scheduler.post_event(event(id, EventKind::TaskSubmitted)));
    executor.run_all();
    auto timer = event(id, EventKind::TimerFired);
    auto schedule = [&](const char* label, Duration delay) {
        timer.event_id = EventId{label};
        return scheduler.schedule_timer(id, clock + delay, timer).value();
    };
    schedule("late", 50ms);
    schedule("first", 5ms);
    schedule("second", 5ms);
    const auto removed = schedule("cancelled", 2ms);
    CK_EXPECT_TRUE(scheduler.cancel_timer(removed));
    CK_EXPECT_FALSE(scheduler.cancel_timer(removed));
    scheduler.poll_timers(clock + 4ms);
    CK_EXPECT_EQ(executor.pending_count(), 0u);
    clock += 5ms;
    scheduler.poll_timers(clock);
    executor.run_all();
    CK_EXPECT_EQ(seen, (std::vector<std::string>{"updated","first","second"}));
    clock += 45ms;
    scheduler.poll_timers(clock);
    executor.run_all();
    CK_EXPECT_EQ(seen.back(), "late");
    CK_EXPECT_EQ(scheduler.update_goal(id, {}, GoalRevision{1}).error().code, ErrorCode::VersionMismatch);
}

CK_TEST(SubtaskJoin, AllPoliciesValidateMembershipAndResolveExactlyOnce) {
    TaskId parent{"root"}, first{"first"}, second{"second"};
    OperationId op{"delegate"};
    for (auto policy : {JoinPolicy::Any, JoinPolicy::All, JoinPolicy::BestEffort}) {
        for (bool first_ok : {false, true}) {
            for (bool second_ok : {false, true}) {
                SubtaskJoinTracker joins;
                CK_EXPECT_FALSE(joins.register_group(parent, {}, op, policy, {}).ok());
                CK_EXPECT_FALSE(joins.register_group(parent, {}, op, policy, {first, first}).ok());
                CK_EXPECT_FALSE(joins.register_group(parent, {}, op, policy, {parent}).ok());
                CK_ASSERT_TRUE(joins.register_group(parent, GoalRevision{4}, op, policy, {first, second}).ok());
                CK_EXPECT_FALSE(joins.register_group(parent, {}, OperationId{"another"}, policy, {first}).ok());
                CK_EXPECT_EQ(joins.active_children_of(parent).size(), 2u);
                SubtaskOutcome one{first, first_ok ? TaskState::Completed : TaskState::Cancelled, {}, {}, {}};
                SubtaskOutcome two{second, second_ok ? TaskState::Completed : TaskState::Failed, {}, {}, {}};
                auto result = joins.on_child_terminal(one);
                const bool early = (policy == JoinPolicy::Any && first_ok) || (policy == JoinPolicy::All && !first_ok);
                CK_EXPECT_EQ(result.has_value(), early);
                CK_EXPECT_FALSE(joins.on_child_terminal(one));
                CK_EXPECT_EQ(joins.active_children_of(parent), (std::vector<TaskId>{second}));
                auto last = joins.on_child_terminal(two);
                if (early) {
                    CK_EXPECT_FALSE(last);
                    CK_EXPECT_EQ(result->children_to_cancel, (std::vector<TaskId>{second}));
                } else {
                    result = std::move(last);
                    CK_ASSERT_TRUE(result);
                    CK_EXPECT_EQ(result->outcomes.size(), 2u);
                    CK_EXPECT_TRUE(result->children_to_cancel.empty());
                }
                CK_EXPECT_EQ(result->succeeded, policy == JoinPolicy::All ? first_ok && second_ok : first_ok || second_ok);
                CK_EXPECT_EQ(result->parent_goal_revision, GoalRevision{4});
                CK_EXPECT_TRUE(joins.active_children_of(parent).empty());
                CK_EXPECT_FALSE(joins.on_child_terminal(two));
            }
        }
    }
}

namespace {
void nested_delegation(IExecutor& executor, ManualExecutor* manual, JoinPolicy policy, bool fail_leaf) {
    Driver driver;
    TaskScheduler scheduler(executor, manual_time());
    const TaskId root{"root"}, branch{"branch"}, leaf{"leaf"}, sibling{"sibling"};
    const OperationId op{"delegate"};
    Latch finished;
    int root_joins = 0;
    auto add_child = [&](const TaskId& parent, const TaskId& id) {
        auto p = params(id.value);
        p.parent_task_id = parent;
        return scheduler.register_task(std::move(p), driver).ok();
    };
    driver.handle = [&](TaskMachine& task, const Event& e, auto now) {
        const auto& id = *e.task_id;
        if (e.kind == EventKind::SubtaskCompleted) {
            const auto* obj = std::get<Value>(e.payload).get_if<Value::Object>();
            CK_ASSERT_TRUE(obj);
            CK_EXPECT_EQ(obj->at("parent_goal_revision"), Value{"1"});
            CK_EXPECT_EQ(obj->at("parent_task_id"), Value{id.value});
            CK_EXPECT_EQ(e.operation_id, op);
            CK_EXPECT_TRUE(task.operations().find(op)->has_terminal_receipt());
            if (id == branch) {
                if (fail_leaf) CK_EXPECT_TRUE(task.fail({ErrorCode::BackendError, "leaf failed"}, now).ok());
                else CK_EXPECT_TRUE(task.complete(now).ok());
            } else {
                ++root_joins;
                CK_EXPECT_EQ(obj->at("succeeded"), Value{!fail_leaf || policy != JoinPolicy::All});
                CK_EXPECT_TRUE(task.complete(now).ok());
                finished.signal();
            }
        } else if (id == root || id == branch) {
            const auto children = id == root ? std::vector<TaskId>{branch, sibling} : std::vector<TaskId>{leaf};
            for (const auto& child : children) CK_ASSERT_TRUE(add_child(id, child));
            Operation delegate;
            delegate.operation_id = op;
            delegate.kind = OperationKind::Delegate;
            CK_ASSERT_TRUE(task.prepare_operation(delegate).ok());
            CK_ASSERT_TRUE(scheduler.register_subtask_group(id, op, id == root ? policy : JoinPolicy::All, children).ok());
            CK_ASSERT_TRUE(task.enter_waiting(now).ok());
            for (const auto& child : children) CK_ASSERT_TRUE(scheduler.post_event(event(child, EventKind::TaskSubmitted)));
        } else if (id == sibling && ((policy == JoinPolicy::Any && !fail_leaf) || (policy == JoinPolicy::All && fail_leaf))) {
            CK_ASSERT_TRUE(task.enter_waiting(now).ok());
        } else if (id == leaf && fail_leaf) {
            CK_ASSERT_TRUE(task.fail({ErrorCode::BackendError, "failed"}, now).ok());
        } else {
            CK_ASSERT_TRUE(task.complete(now).ok());
        }
    };
    CK_ASSERT_TRUE(scheduler.register_task(params("root"), driver).ok());
    CK_ASSERT_TRUE(scheduler.post_event(event(root, EventKind::TaskSubmitted)));
    if (manual) manual->run_all();
    CK_ASSERT_TRUE(finished.wait());
    scheduler.shutdown();
    CK_EXPECT_EQ(root_joins, 1);
    const auto snap = scheduler.query_task(sibling).value();
    if ((policy == JoinPolicy::Any && !fail_leaf) || (policy == JoinPolicy::All && fail_leaf)) {
        CK_EXPECT_EQ(snap.task().state, TaskState::Cancelled);
        CK_EXPECT_EQ(snap.task().cancel_reason, CancelReason::ParentCancelled);
    }
}
}  // namespace

CK_TEST(Scheduler, NestedDelegationUsesNoWorkerWhileWaiting) {
    for (auto policy : {JoinPolicy::Any, JoinPolicy::All, JoinPolicy::BestEffort}) {
        for (bool fail : {false, true}) {
            ManualExecutor manual;
            nested_delegation(manual, &manual, policy, fail);
            ThreadPoolExecutor single(1);
            nested_delegation(single, nullptr, policy, fail);
        }
    }
}

CK_TEST(Scheduler, LateReceiptsAfterCompletionOrCancellationRemainAuditable) {
    for (bool cancel : {false, true}) {
        ManualExecutor executor;
        Driver driver;
        TaskScheduler scheduler(executor, manual_time());
        TaskId id{"task"};
        Operation submitted;
        // Manual executor, inspected only after shutdown while the registered task still lives.
        const std::vector<OperationAuditEntry>* audit = nullptr;
        int calls = 0;
        driver.handle = [&](TaskMachine& task, const Event&, auto now) {
            ++calls;
            Operation op;
            op.operation_id = OperationId{"read"};
            submitted = task.prepare_operation(std::move(op)).value();
            audit = &task.operations().audit_log();
            if (cancel) CK_EXPECT_TRUE(task.enter_waiting(now).ok());
            else CK_EXPECT_TRUE(task.complete(now).ok());
        };
        CK_ASSERT_TRUE(scheduler.register_task(params("task"), driver).ok());
        CK_ASSERT_TRUE(scheduler.post_event(event(id, EventKind::TaskSubmitted)));
        executor.run_all();
        if (cancel) {
            CK_ASSERT_TRUE(scheduler.cancel_task(id, CancelReason::SystemShutdown).ok());
            CK_EXPECT_TRUE(submitted.cancel_token.is_cancelled());
        }
        auto receipt = event(id, EventKind::OperationCompleted);
        receipt.operation_id = submitted.operation_id;
        Observation obs;
        obs.task_id = id;
        obs.operation_id = submitted.operation_id;
        obs.goal_revision = submitted.goal_revision;
        obs.status = OperationStatus::Unknown;
        receipt.payload = obs;
        IEventSink& sink = scheduler;
        CK_ASSERT_TRUE(sink.post_event(receipt));
        obs.status = OperationStatus::Succeeded;
        receipt.payload = obs;
        CK_ASSERT_TRUE(sink.post_event(receipt));
        CK_ASSERT_TRUE(sink.post_event(receipt));
        executor.run_all();
        scheduler.shutdown();
        auto snapshot = scheduler.query_task(id).value();
        CK_ASSERT_TRUE(audit);
        CK_ASSERT_EQ(audit->size(), 3u);
        CK_EXPECT_TRUE((*audit)[0].is_late);
        CK_EXPECT_TRUE((*audit)[1].is_reconciliation && (*audit)[1].is_late);
        CK_EXPECT_TRUE((*audit)[2].is_duplicate && (*audit)[2].is_late);
        CK_EXPECT_EQ(calls, 1);
        CK_EXPECT_EQ(snapshot.task().state, cancel ? TaskState::Cancelled : TaskState::Completed);
        CK_EXPECT_TRUE(snapshot.task().in_flight.empty());
        CK_ASSERT_TRUE(snapshot.task().last_observation);
        CK_EXPECT_TRUE(snapshot.task().last_observation->is_late);
        CK_EXPECT_EQ(snapshot.task().last_observation->status, OperationStatus::Succeeded);
        if (cancel) CK_EXPECT_EQ(snapshot.task().cancel_reason, CancelReason::SystemShutdown);
    }
}

CK_TEST(Scheduler, DelayedJoinAuditsDelegateAfterGoalChangeAndPreservesWait) {
    ManualExecutor executor;
    Driver driver;
    TaskScheduler scheduler(executor, manual_time());
    TaskId parent{"p"}, child{"c"};
    OperationId delegate{"delegate"};
    int parent_calls = 0;
    driver.handle = [&](TaskMachine& task, const Event& e, auto now) {
        if (*e.task_id == child) {
            CK_EXPECT_TRUE(task.complete(now).ok());
            return;
        }
        ++parent_calls;
        if (e.kind == EventKind::TaskSubmitted) {
            Operation op;
            op.operation_id = delegate;
            op.kind = OperationKind::Delegate;
            CK_ASSERT_TRUE(task.prepare_operation(op).ok());
            CK_ASSERT_TRUE(scheduler.register_subtask_group(parent, delegate, JoinPolicy::All, {child}).ok());
        }
        CK_ASSERT_TRUE(task.enter_waiting(now).ok());
    };
    CK_ASSERT_TRUE(scheduler.register_task(params("p"), driver).ok());
    auto p = params("c");
    p.parent_task_id = parent;
    CK_ASSERT_TRUE(scheduler.register_task(p, driver).ok());
    CK_EXPECT_FALSE(scheduler.register_subtask_group(parent, delegate, JoinPolicy::All, {TaskId{"other"}}).ok());
    CK_EXPECT_FALSE(scheduler.register_subtask_group(child, delegate, JoinPolicy::All, {parent}).ok());
    CK_ASSERT_TRUE(scheduler.post_event(event(parent, EventKind::TaskSubmitted)));
    executor.run_all();
    CK_ASSERT_TRUE(scheduler.update_goal(parent, {}, GoalRevision{1}).ok());
    executor.run_all();
    CK_ASSERT_TRUE(scheduler.post_event(event(child, EventKind::TaskSubmitted)));
    executor.run_all();
    const auto snap = scheduler.query_task(parent).value();
    CK_EXPECT_EQ(parent_calls, 2);
    CK_EXPECT_EQ(snap.task().state, TaskState::Waiting);
    CK_EXPECT_TRUE(snap.task().in_flight.empty());
    CK_ASSERT_TRUE(snap.task().last_observation);
    CK_EXPECT_EQ(snap.task().last_observation->operation_id, delegate);
    CK_EXPECT_EQ(snap.task().last_observation->goal_revision, GoalRevision{1});
    CK_EXPECT_TRUE(snap.task().last_observation->is_late);
}

CK_TEST(Scheduler, RegisteringGroupAfterChildrenFinishIncludesEveryKnownOutcome) {
    ManualExecutor executor;
    Driver driver;
    TaskScheduler scheduler(executor, manual_time());
    TaskId parent{"p"}, a{"a"}, b{"b"};
    int joined = 0;
    driver.handle = [&](TaskMachine& task, const Event& e, auto now) {
        if (*e.task_id == a) CK_EXPECT_TRUE(task.complete(now).ok());
        else if (*e.task_id == b) CK_EXPECT_TRUE(task.fail({ErrorCode::BackendError, "reader", "sensor"}, now).ok());
        else if (e.kind == EventKind::TaskSubmitted) CK_EXPECT_TRUE(task.enter_waiting(now).ok());
        else {
            ++joined;
            const auto& payload = *std::get<Value>(e.payload).get_if<Value::Object>();
            const auto& outcomes = *payload.at("outcomes").get_if<Value::Array>();
            CK_EXPECT_EQ(outcomes.size(), 2u);
            CK_EXPECT_TRUE(payload.at("children_to_cancel").get_if<Value::Array>()->empty());
            CK_EXPECT_EQ(payload.at("succeeded"), Value{true});
            const auto& second = *outcomes[1].get_if<Value::Object>();
            CK_EXPECT_EQ(second.at("terminal_error").get_if<Value::Object>()->at("source"), Value{"sensor"});
        }
    };
    CK_ASSERT_TRUE(scheduler.register_task(params("p"), driver).ok());
    CK_ASSERT_TRUE(scheduler.post_event(event(parent, EventKind::TaskSubmitted)));
    for (const auto& id : {a, b}) {
        auto p = params(id.value);
        p.parent_task_id = parent;
        CK_ASSERT_TRUE(scheduler.register_task(p, driver).ok());
        CK_ASSERT_TRUE(scheduler.post_event(event(id, EventKind::TaskSubmitted)));
    }
    executor.run_all();
    CK_ASSERT_TRUE(scheduler.register_subtask_group(parent, OperationId{"op"}, JoinPolicy::Any, {a, b}).ok());
    executor.run_all();
    CK_EXPECT_EQ(joined, 1);
    auto p = params("orphan");
    p.parent_task_id = a;
    CK_EXPECT_EQ(scheduler.register_task(p, driver).error().code, ErrorCode::IllegalStateTransition);
}
