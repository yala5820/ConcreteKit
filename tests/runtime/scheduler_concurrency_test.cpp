#include "scheduler_test_support.hpp"
#include "ck_test.hpp"

#include <atomic>
#include <thread>
#include <vector>

using namespace scheduler_test;

CK_TEST(Executor, ManualAndPoolDrainAndRejectAfterShutdown) {
    ManualExecutor manual;
    int count = 0;
    CK_ASSERT_TRUE(manual.post([&] {
        CK_EXPECT_FALSE(manual.run_one());
        ++count;
    }));
    CK_ASSERT_TRUE(manual.post([&] { ++count; }));
    manual.shutdown();
    CK_EXPECT_EQ(count, 2);
    CK_EXPECT_EQ(manual.pending_count(), 0u);
    CK_EXPECT_FALSE(manual.post([] {}));
    std::atomic<int> processed{0};
    ThreadPoolExecutor pool(0);
    Latch start;
    CK_ASSERT_TRUE(pool.post([&] { start.wait(); pool.shutdown(); }));
    for (int i = 0; i < 32; ++i) CK_ASSERT_TRUE(pool.post([&] { ++processed; }));
    start.signal();
    std::thread other([&] { pool.shutdown(); });
    pool.shutdown();
    other.join();
    CK_EXPECT_EQ(processed.load(), 32);
    CK_EXPECT_FALSE(pool.post([] {}));
}

CK_TEST(Scheduler, ManyProducersStrictStrandAndIndependentTasksOverlap) {
    ThreadPoolExecutor pool(4);
    Driver driver;
    TaskScheduler scheduler(pool, manual_time());
    TaskId a{"a"}, b{"b"};
    Latch a_started, b_started, all;
    std::atomic<int> active{0}, errors{0}, delivered{0};
    constexpr int events = 6 * 200;
    driver.handle = [&](auto&, const Event& e, auto) {
        if (*e.task_id == b) {
            b_started.signal();
            return;
        }
        if (++active != 1) ++errors;
        if (e.kind == EventKind::TaskSubmitted) {
            a_started.signal();
            if (!b_started.wait()) ++errors;
        } else {
            if (++delivered == events) all.signal();
        }
        --active;
    };
    CK_ASSERT_TRUE(scheduler.register_task(params("a"), driver).ok());
    CK_ASSERT_TRUE(scheduler.register_task(params("b"), driver).ok());
    CK_ASSERT_TRUE(scheduler.post_event(event(a, EventKind::TaskSubmitted)));
    CK_ASSERT_TRUE(a_started.wait());
    CK_ASSERT_TRUE(scheduler.post_event(event(b, EventKind::TaskSubmitted)));
    std::vector<std::thread> producers;
    for (int i = 0; i < 6; ++i) {
        producers.emplace_back([&] {
            for (int j = 0; j < 200; ++j) if (!scheduler.post_event(event(a))) ++errors;
        });
    }
    for (auto& thread : producers) thread.join();
    CK_EXPECT_TRUE(all.wait());
    scheduler.shutdown();
    CK_EXPECT_EQ(delivered.load(), events);
    CK_EXPECT_EQ(errors.load(), 0);
}

CK_TEST(Scheduler, BackgroundEarlierTimerAndPromptShutdownWithLongDeadline) {
    ThreadPoolExecutor pool(1);
    Driver driver;
    TaskScheduler scheduler(pool);
    TaskId id{"t"};
    Latch started, fired;
    std::atomic<int> timers{0};
    driver.handle = [&](auto&, const Event& e, auto) {
        if (e.kind == EventKind::TaskSubmitted) started.signal();
        else { ++timers; fired.signal(); }
    };
    CK_ASSERT_TRUE(scheduler.register_task(params("t"), driver).ok());
    CK_ASSERT_TRUE(scheduler.post_event(event(id, EventKind::TaskSubmitted)));
    CK_ASSERT_TRUE(started.wait());
    auto timer = event(id, EventKind::TimerFired);
    const auto now = std::chrono::steady_clock::now();
    CK_ASSERT_TRUE(scheduler.schedule_timer(id, now + 1h, timer).ok());
    auto removed = scheduler.schedule_timer(id, now + 30min, timer).value();
    CK_ASSERT_TRUE(scheduler.cancel_timer(removed));
    CK_ASSERT_TRUE(scheduler.schedule_timer(id, now, timer).ok());
    CK_ASSERT_TRUE(fired.wait());
    const auto before = std::chrono::steady_clock::now();
    scheduler.shutdown();
    CK_EXPECT_TRUE(std::chrono::steady_clock::now() - before < 1s);
    CK_EXPECT_EQ(timers.load(), 1);
    CK_EXPECT_FALSE(scheduler.schedule_timer(id, now, timer).ok());
}

CK_TEST(Scheduler, ImmediateCancellationWhileDriverActiveAndRecursiveWaitingDescendants) {
    ThreadPoolExecutor pool(2);
    Driver driver;
    TaskScheduler scheduler(pool, manual_time());
    TaskId parent{"p"}, child{"c"}, grandchild{"g"};
    Latch p_ready, c_ready, g_ready, release;
    CancelToken op_token;
    std::atomic<int> errors{0};
    driver.handle = [&](TaskMachine& task, const Event& e, auto now) {
        if (e.kind == EventKind::ExternalSignal) {
            Operation op;
            op.operation_id = OperationId{"active"};
            op_token = task.prepare_operation(op).value().cancel_token;
            p_ready.signal();
            if (!release.wait()) ++errors;
        } else if (*e.task_id != parent) {
            if (!task.enter_waiting(now).ok()) ++errors;
            (*e.task_id == child ? c_ready : g_ready).signal();
        }
    };
    CK_ASSERT_TRUE(scheduler.register_task(params("p"), driver).ok());
    auto c = params("c");
    c.parent_task_id = parent;
    CK_ASSERT_TRUE(scheduler.register_task(c, driver).ok());
    auto g = params("g");
    g.parent_task_id = child;
    CK_ASSERT_TRUE(scheduler.register_task(g, driver).ok());
    for (const auto& id : {parent, child, grandchild}) {
        CK_ASSERT_TRUE(scheduler.post_event(event(id, EventKind::TaskSubmitted)));
    }
    CK_ASSERT_TRUE(c_ready.wait() && g_ready.wait());
    CK_ASSERT_TRUE(scheduler.post_event(event(parent)));
    CK_ASSERT_TRUE(p_ready.wait());
    CK_EXPECT_TRUE(scheduler.cancel_task(parent, CancelReason::TimedOut).ok());
    CK_EXPECT_TRUE(op_token.is_cancelled());
    release.signal();
    scheduler.shutdown();
    for (const auto& id : {parent, child, grandchild}) {
        auto snap = scheduler.query_task(id).value();
        CK_EXPECT_EQ(snap.task().state, TaskState::Cancelled);
        CK_EXPECT_EQ(snap.task().cancel_reason, id == parent ? CancelReason::TimedOut : CancelReason::ParentCancelled);
    }
    CK_EXPECT_EQ(errors.load(), 0);
}

CK_TEST(Scheduler, ConcurrentControlQueriesAndShutdownWaitForTheActiveDriver) {
    ThreadPoolExecutor pool(3);
    Driver driver;
    TaskScheduler scheduler(pool, manual_time());
    TaskId id{"busy"};
    Latch active, release, begin;
    std::atomic<int> errors{0}, finished{0};
    driver.handle = [&](auto& task, const Event& e, auto) {
        task.set_fact("event", e.task_id->value);
        if (e.kind == EventKind::TaskSubmitted) {
            active.signal();
            if (!release.wait()) ++errors;
            ++finished;
        }
    };
    CK_ASSERT_TRUE(scheduler.register_task(params("busy"), driver).ok());
    CK_ASSERT_TRUE(scheduler.register_task(params("other"), driver).ok());
    CK_ASSERT_TRUE(scheduler.post_event(event(id, EventKind::TaskSubmitted)));
    CK_ASSERT_TRUE(active.wait());
    std::vector<std::thread> callers;
    for (int i = 0; i < 3; ++i) {
        callers.emplace_back([&] {
            begin.wait();
            for (int j = 0; j < 100; ++j) {
                const auto snap = scheduler.query_task(id);
                if (!snap.ok() || snap.value().task().task_id != id) ++errors;
                (void)scheduler.update_goal(TaskId{"other"}, TaskGoal{"new", {}, {}});
                (void)scheduler.post_event(event(id));
            }
        });
    }
    callers.emplace_back([&] { begin.wait(); (void)scheduler.update_goal(id, {}); });
    callers.emplace_back([&] { begin.wait(); (void)scheduler.cancel_task(id); });
    for (int i = 0; i < 2; ++i) {
        callers.emplace_back([&] {
            begin.wait();
            scheduler.shutdown();
            if (finished != 1) ++errors;
        });
    }
    begin.signal();
    release.signal();
    for (auto& t : callers) t.join();
    CK_EXPECT_EQ(errors.load(), 0);
    CK_EXPECT_FALSE(scheduler.post_event(event(id)));
    CK_EXPECT_FALSE(scheduler.update_goal(id, {}).ok());
    CK_EXPECT_FALSE(scheduler.cancel_task(id).ok());
}

CK_TEST(Scheduler, ClosedExecutorRejectsIntakeAndQueuedTicketsOutliveScheduler) {
    ManualExecutor executor;
    Driver driver;
    int calls = 0;
    driver.handle = [&](auto&, const auto&, auto) { ++calls; };
    {
        TaskScheduler scheduler(executor, manual_time());
        CK_ASSERT_TRUE(scheduler.register_task(params("t"), driver).ok());
        CK_ASSERT_TRUE(scheduler.post_event(event(TaskId{"t"}, EventKind::TaskSubmitted)));
    }
    CK_EXPECT_EQ(calls, 1);
    executor.run_all();
    CK_EXPECT_EQ(calls, 1);
    executor.shutdown();
    TaskScheduler another(executor, manual_time());
    CK_ASSERT_TRUE(another.register_task(params("t"), driver).ok());
    CK_EXPECT_FALSE(another.post_event(event(TaskId{"t"}, EventKind::TaskSubmitted)));
}

CK_TEST(Scheduler, BusyDriverNeverWaitsOnAnotherStrandAndExternalUpdateCommitsAtTurnBoundary) {
    ThreadPoolExecutor pool(2);
    Driver driver;
    TaskScheduler scheduler(pool, manual_time());
    TaskId a{"a"}, b{"b"};
    Latch entered, tried_update, release, updated;
    std::atomic<int> failures{0};
    driver.handle = [&](TaskMachine& task, const Event& e, auto) {
        if (e.kind == EventKind::GoalUpdated) {
            const auto snapshot = scheduler.query_task(a);
            if (!snapshot.ok() || snapshot.value().task().goal_revision != GoalRevision{2}) ++failures;
            updated.signal();
        } else if (*e.task_id == a) {
            entered.signal();
            if (!release.wait()) ++failures;
            task.set_fact("turn_finished", true);
        } else {
            auto attempt = scheduler.update_goal(a, {});
            if (attempt.ok() || attempt.error().code != ErrorCode::ResourceUnavailable) ++failures;
            tried_update.signal();
        }
    };
    CK_ASSERT_TRUE(scheduler.register_task(params("a"), driver).ok());
    CK_ASSERT_TRUE(scheduler.register_task(params("b"), driver).ok());
    CK_ASSERT_TRUE(scheduler.post_event(event(a, EventKind::TaskSubmitted)));
    CK_ASSERT_TRUE(entered.wait());
    CK_ASSERT_TRUE(scheduler.post_event(event(b, EventKind::TaskSubmitted)));
    CK_ASSERT_TRUE(tried_update.wait());
    std::thread caller([&] {
        auto revision = scheduler.update_goal(a, TaskGoal{"revised", {}, {}}, GoalRevision{1});
        if (!revision.ok() || revision.value() != GoalRevision{2}) ++failures;
    });
    release.signal();
    caller.join();
    CK_EXPECT_TRUE(updated.wait());
    scheduler.shutdown();
    auto snap = scheduler.query_task(a).value();
    CK_EXPECT_EQ(snap.task().facts.at("turn_finished"), Value{true});
    CK_EXPECT_EQ(failures.load(), 0);
}

CK_TEST(Scheduler, ShutdownFromDriverAndMultipleOwnersDrainSingleThreadTurnsOnce) {
    ThreadPoolExecutor executor(1);
    Driver driver;
    TaskScheduler scheduler(executor, manual_time());
    Latch entered, request_close, closed, release;
    std::atomic<int> in_driver{0}, errors{0}, calls{0};
    driver.handle = [&](auto&, const Event& e, auto) {
        if (++in_driver != 1) ++errors;
        if (e.task_id->value == "first") {
            entered.signal();
            if (!request_close.wait()) ++errors;
            scheduler.shutdown();
            closed.signal();
            if (!release.wait()) ++errors;
        }
        ++calls;
        --in_driver;
    };
    CK_ASSERT_TRUE(scheduler.register_task(params("first"), driver).ok());
    CK_ASSERT_TRUE(scheduler.post_event(event(TaskId{"first"}, EventKind::TaskSubmitted)));
    CK_ASSERT_TRUE(entered.wait());
    for (int i = 0; i < 8; ++i) {
        auto p = params(std::to_string(i));
        CK_ASSERT_TRUE(scheduler.register_task(p, driver).ok());
        CK_ASSERT_TRUE(scheduler.post_event(event(p.task_id, EventKind::TaskSubmitted)));
    }
    request_close.signal();
    CK_ASSERT_TRUE(closed.wait());
    CK_EXPECT_FALSE(scheduler.post_event(event(TaskId{"first"})));
    std::thread owner([&] { scheduler.shutdown(); });
    std::thread second([&] { scheduler.shutdown(); });
    release.signal();
    owner.join();
    second.join();
    CK_EXPECT_EQ(errors.load(), 0);
    CK_EXPECT_EQ(calls.load(), 9);
}
